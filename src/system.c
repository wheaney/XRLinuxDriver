#include "files.h"
#include "logging.h"
#include "strings.h"

#include <dirent.h>
#include <ifaddrs.h>
#include <json-c/json.h>
#include <net/if.h>
#include <netinet/in.h>
#include <openssl/sha.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define NET_INTERFACE_COUNT 2
const char *network_interfaces[NET_INTERFACE_COUNT] = {"eth0", "wlan0"};

// must match DEVICE_LICENSE_FILE_NAME in plugins/device_license.c
#define LICENSE_FILE_NAME_FORMAT "%.8s_license.json"

#define MACHINE_ID_PATH "/etc/machine-id"
#define MACHINE_ID_LENGTH 32

static char *hex_string(const unsigned char *bytes, size_t length) {
    char *hex = calloc(1, length * 2 + 1);
    if (!hex) return NULL;
    for (size_t i = 0; i < length; i++)
        sprintf(hex + (i * 2), "%02x", bytes[i]);
    return hex;
}

static bool is_zero_mac(const unsigned char *mac) {
    for (int i = 0; i < 6; ++i) {
        if (mac[i] != 0) return false;
    }
    return true;
}

// Legacy hardware id format: SHA-256 of the lowercase, colon-separated MAC address.
// Must not change, or existing license files will stop matching.
static char *mac_hash(const unsigned char *mac) {
    char mac_str[18];
    snprintf(mac_str, sizeof(mac_str), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256((unsigned char*)mac_str, strlen(mac_str), hash);

    return hex_string(hash, SHA256_DIGEST_LENGTH);
}

// Hash of the interface's current MAC address
static bool get_mac_address_hash(char **mac_address_hash, const char *interface) {
    int fd;
    struct ifreq ifr;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return false;

    memset(&ifr, 0, sizeof(ifr));
    ifr.ifr_addr.sa_family = AF_INET;
    strncpy(ifr.ifr_name, interface, IFNAMSIZ-1);

    bool found = false;
    if (ioctl(fd, SIOCGIFHWADDR, &ifr) >= 0) {
        unsigned char *mac = (unsigned char *)ifr.ifr_hwaddr.sa_data;
        if (!is_zero_mac(mac)) {
            *mac_address_hash = mac_hash(mac);
            found = *mac_address_hash != NULL;
        }
    }
    close(fd);

    return found;
}

// The original hardware id logic: eth0 or wlan0, else the first (sorted) interface with an IPv4 address.
static bool get_legacy_hardware_id_once(char **hardware_id) {
    bool found = false;

    // check these first so that hardwareIds don't change from the old logic here
    for (int i = 0; i < NET_INTERFACE_COUNT && !found; i++) {
        found = get_mac_address_hash(hardware_id, network_interfaces[i]);
    }

    if (!found) {
        // find and sort the remaining interfaces before generating a hash
        // in an attempt to get a consistent hardwareId
        struct ifaddrs *ifaddr, *ifa;
        char **remaining_interfaces = NULL;
        int remaining_count = 0;

        if (getifaddrs(&ifaddr) != -1) {
            for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
                if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET ||
                    in_array(ifa->ifa_name, network_interfaces, NET_INTERFACE_COUNT))
                    continue;
                remaining_count++;
            }

            if (remaining_count > 0) {
                remaining_interfaces = malloc(remaining_count * sizeof(char*));
                if (remaining_interfaces == NULL) {
                    log_error("Memory allocation failed\n");
                    freeifaddrs(ifaddr);
                    return false;
                }

                int index = 0;
                for (ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
                    if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET ||
                        in_array(ifa->ifa_name, network_interfaces, NET_INTERFACE_COUNT))
                        continue;
                    remaining_interfaces[index++] = strdup(ifa->ifa_name);
                }

                // sort by ifa->ifa_name
                qsort(remaining_interfaces, remaining_count, sizeof(char*), compare_strings);
                for (int i = 0; i < remaining_count && !found; i++) {
                    found = get_mac_address_hash(hardware_id, remaining_interfaces[i]);
                }

                for (int i = 0; i < remaining_count; i++) {
                    free(remaining_interfaces[i]);
                }
                free(remaining_interfaces);
            }
            freeifaddrs(ifaddr);
        }
    }

    return found;
}

#define RETRY_ATTEMPTS 6
#define RETRY_DELAY_SEC 5 // with 6 retries: 30 seconds of total attempts

static bool get_legacy_hardware_id(char **hardware_id) {
    int attempts = 0;
    bool found = false;
    while (!found && attempts <= RETRY_ATTEMPTS) {
        found = get_legacy_hardware_id_once(hardware_id);
        if (!found && ++attempts <= RETRY_ATTEMPTS) {
            log_error("Failed to get hardwareId, retrying in %d seconds\n", RETRY_DELAY_SEC);
            sleep(RETRY_DELAY_SEC);
        }
    }
    return found;
}

// Hardware id derived from the machine id, which doesn't change with the network.
// Returns NULL if there's no usable machine id.
static char *get_machine_id_hardware_id() {
    char machine_id[MACHINE_ID_LENGTH + 1] = {0};
    FILE *file = fopen(MACHINE_ID_PATH, "r");
    if (!file) return NULL;
    size_t length = fread(machine_id, 1, MACHINE_ID_LENGTH, file);
    fclose(file);
    if (length != MACHINE_ID_LENGTH) return NULL;

    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256((unsigned char *)machine_id, MACHINE_ID_LENGTH, hash);
    return hex_string(hash, SHA256_DIGEST_LENGTH);
}

// True if a license file is saved for this exact hardware id. Only the hardware id is checked here;
// the license plugin still verifies the signature, expiry, etc. when it loads the file.
static bool has_saved_license(const char *hardware_id) {
    char file_name[64];
    snprintf(file_name, sizeof(file_name), LICENSE_FILE_NAME_FORMAT, hardware_id);
    char *path = get_state_file_path(file_name);
    if (!path) return false;

    FILE *file = fopen(path, "r");
    free(path);
    if (!file) return false;

    bool match = false;
    fseek(file, 0, SEEK_END);
    long length = ftell(file);
    fseek(file, 0, SEEK_SET);
    char *buffer = length > 0 ? calloc(1, length + 1) : NULL;
    if (buffer && fread(buffer, 1, length, file) == (size_t)length) {
        json_object *root = json_tokener_parse(buffer);
        json_object *license = NULL;
        if (root && json_object_object_get_ex(root, "license", &license)) {
            json_object *license_root = json_tokener_parse(json_object_get_string(license));
            json_object *license_hardware_id = NULL;
            if (license_root && json_object_object_get_ex(license_root, "hardwareId", &license_hardware_id)) {
                const char *saved_id = json_object_get_string(license_hardware_id);
                match = saved_id && strcmp(saved_id, hardware_id) == 0;
            }
            if (license_root) json_object_put(license_root);
        }
        if (root) json_object_put(root);
    }
    free(buffer);
    fclose(file);

    return match;
}

// True if any license file has been saved, e.g. for a legacy hardware id
static bool has_any_saved_license() {
    bool found = false;
    char *state_dir = get_state_file_path("");
    if (!state_dir) return false;

    DIR *dir = opendir(state_dir);
    if (dir) {
        struct dirent *entry;
        while (!found && (entry = readdir(dir)) != NULL) {
            const char *suffix = "_license.json";
            size_t name_length = strlen(entry->d_name);
            size_t suffix_length = strlen(suffix);
            found = name_length > suffix_length &&
                    strcmp(entry->d_name + name_length - suffix_length, suffix) == 0;
        }
        closedir(dir);
    }
    free(state_dir);

    return found;
}

// Resolve the hardware id:
//   1. derive it from the machine id; use it if a license is already saved for it
//   2. otherwise, if license files exist, use the legacy MAC-based id if one matches it
//   3. otherwise use the machine-id-based id (a new license will be requested for it)
//   4. with no usable machine id, fall back to the legacy MAC-based id
static char *resolve_hardware_id() {
    char *hardware_id = get_machine_id_hardware_id();
    if (hardware_id && has_saved_license(hardware_id)) return hardware_id;

    char *legacy_hardware_id = NULL;
    if (has_any_saved_license() && get_legacy_hardware_id_once(&legacy_hardware_id) &&
            has_saved_license(legacy_hardware_id)) {
        free(hardware_id);
        return legacy_hardware_id;
    }
    free(legacy_hardware_id);

    if (hardware_id) return hardware_id;
    if (get_legacy_hardware_id(&legacy_hardware_id)) return legacy_hardware_id;
    return NULL;
}

pthread_mutex_t get_hardware_id_lock = PTHREAD_MUTEX_INITIALIZER;
char *get_hardware_id() {
    static char *hardware_id = NULL;
    static bool no_hardware_id = false;

    pthread_mutex_lock(&get_hardware_id_lock);
    if (!hardware_id && !no_hardware_id) {
        hardware_id = resolve_hardware_id();
        no_hardware_id = !hardware_id;
        if (hardware_id) log_message("Using hardware id %s\n", hardware_id);
    }
    pthread_mutex_unlock(&get_hardware_id_lock);

    return hardware_id;
}
