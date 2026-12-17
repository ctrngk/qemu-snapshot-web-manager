#include "libvirt_storage.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <jansson.h>
#include <libvirt/virterror.h>
#include <libxml/parser.h>
#include <limits.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/fs.h>
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <sys/vfs.h>
#endif

extern char **environ;

#define STORAGE_NS "urn:qswm:clone-storage:1"
#define SNAPSHOT_METADATA_PREFIX "qswm:snapshot:v1\n"
#define EXPORT_MANIFEST ".qswm-export.json"
#define MAX_BACKING_DEPTH 256

static const char *const snapshot_domain_tags[] = {"domain", "inactiveDomain"};
static const char *const snapshot_disk_tags[] = {"disks", "revertDisks"};

typedef struct {
    char *source;
    char *destination;
    char *backing_file;
    const char *format;             /* "raw", "qcow2" or NULL for non-disk state */
    size_t backing;                 /* index, or SIZE_MAX */
    struct stat stat;
    bool owned;
    bool firmware;
    bool created;
    bool missing;
    bool rebased;
} image_t;

typedef struct {
    xmlDocPtr xml;
    bool current;
} snapshot_t;

typedef struct {
    virConnectPtr connection;
    image_t *images;
    size_t count;
    size_t capacity;
    xmlDocPtr domain;
    snapshot_t *snapshots;
    int snapshot_count;
    size_t first_disk;
    char *directory;
    const char *rename_source;
    bool mount_permissions;
    char *export_inventory;
    json_t *macs;
    char uuid[VIR_UUID_STRING_BUFLEN];
    vm_clone_progress_fn progress;
    uint64_t bytes_written;
    char *error;
    size_t error_size;
} storage_t;

static int fail(storage_t *storage, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(storage->error, storage->error_size, format, args);
    va_end(args);
    return -1;
}

static int libvirt_failed(storage_t *storage, const char *action)
{
    const virError *error = virGetLastError();
    return fail(storage, "%s: %s", action, error && error->message
                ? error->message : "unknown libvirt error");
}

static xmlNodePtr child(xmlNodePtr parent, const char *name)
{
    for (xmlNodePtr node = parent ? parent->children : NULL; node; node = node->next)
        if (node->type == XML_ELEMENT_NODE && !node->ns &&
            xmlStrEqual(node->name, BAD_CAST name))
            return node;
    return NULL;
}

/* Unmarked descriptions are the plain text used by older snapshots. */
json_t *lv_snapshot_labels_read(const char *description)
{
    if (!str_starts_with(description, SNAPSHOT_METADATA_PREFIX))
        return NULL;

    json_t *metadata = json_loads(description + sizeof(SNAPSHOT_METADATA_PREFIX) - 1,
                                  JSON_REJECT_DUPLICATES, NULL);
    const char *name = json_string_value(json_object_get(metadata, "name"));
    if (!name || !*name || !json_is_string(json_object_get(metadata, "description"))) {
        json_decref(metadata);
        return NULL;
    }
    return metadata;
}

char *lv_snapshot_labels_format(const char *name, const char *description,
                               const char *origin)
{
    json_t *metadata = json_pack("{s:s, s:s}", "name", name,
                                 "description", description ? description : "");
    if (!metadata)
        return NULL;
    char *json = NULL;
    if (!origin || json_object_set_new(metadata, "label_origin", json_string(origin)) == 0)
        json = json_dumps(metadata, JSON_COMPACT | JSON_ENSURE_ASCII);
    json_decref(metadata);
    char *result = json ? str_fmt("%s%s", SNAPSHOT_METADATA_PREFIX, json) : NULL;
    free(json);
    return result;
}

int lv_snapshot_set_description(xmlNodePtr snapshot, const char *description)
{
    if (!snapshot || !description)
        return -1;

    xmlNodePtr node = child(snapshot, "description");
    if (!node)
        node = xmlNewChild(snapshot, NULL, BAD_CAST "description", NULL);
    if (!node)
        return -1;
    xmlNodePtr text = xmlNewText(BAD_CAST description);
    if (!text)
        return -1;
    xmlNodeSetContent(node, NULL);
    xmlAddChild(node, text);
    return 0;
}

static bool is_element(xmlNodePtr node, const char *name)
{
    return node && node->type == XML_ELEMENT_NODE && !node->ns &&
           xmlStrEqual(node->name, BAD_CAST name);
}

static bool property_is(xmlNodePtr node, const char *key, const char *value)
{
    xmlChar *property = node ? xmlGetProp(node, BAD_CAST key) : NULL;
    bool equal = xmlStrEqual(property, BAD_CAST value);
    xmlFree(property);
    return equal;
}

static xmlDocPtr parse_xml(char *text)
{
    if (!text)
        return NULL;

    xmlDocPtr xml = xmlReadDoc(BAD_CAST text, NULL, NULL, XML_PARSE_NONET);
    free(text);
    if (xml && (xml->intSubset || xml->extSubset)) {
        xmlFreeDoc(xml);
        return NULL;
    }
    return xml;
}

static bool same_file(const struct stat *first, const struct stat *second)
{
    return first->st_dev == second->st_dev && first->st_ino == second->st_ino;
}

static bool unchanged(const struct stat *first, const struct stat *second)
{
#ifdef __APPLE__
    return same_file(first, second) && first->st_size == second->st_size &&
           first->st_mtimespec.tv_sec == second->st_mtimespec.tv_sec &&
           first->st_mtimespec.tv_nsec == second->st_mtimespec.tv_nsec;
#else
    return same_file(first, second) && first->st_size == second->st_size &&
           first->st_mtim.tv_sec == second->st_mtim.tv_sec &&
           first->st_mtim.tv_nsec == second->st_mtim.tv_nsec;
#endif
}

static int wait_command(pid_t pid)
{
    int status;
    pid_t result;
    do {
        result = waitpid(pid, &status, 0);
    } while (result < 0 && errno == EINTR);
    return result == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

/* Query one qcow2 image. Its backing files are inspected separately. */
json_t *lv_qcow2_info(const char *path, int allow_in_use)
{
    int output[2];
    if (pipe(output) < 0)
        return NULL;

    posix_spawn_file_actions_t actions;
    pid_t pid;
    int rc = posix_spawn_file_actions_init(&actions);
    if (!rc) {
        rc = posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO);
        if (!rc)
            rc = posix_spawn_file_actions_addclose(&actions, output[0]);
        if (!rc)
            rc = posix_spawn_file_actions_addclose(&actions, output[1]);
        if (!rc) {
            char *argv[8] = {"qemu-img", "info", "-f", "qcow2", "--output=json"};
            size_t argc = 5;
            if (allow_in_use)
                argv[argc++] = "-U";
            argv[argc++] = (char *)path;
            argv[argc] = NULL;
            rc = posix_spawnp(&pid, argv[0], &actions, NULL, argv, environ);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    close(output[1]);
    if (rc) {
        close(output[0]);
        return NULL;
    }

    FILE *stream = fdopen(output[0], "r");
    json_t *info = stream ? json_loadf(stream, 0, NULL) : NULL;
    if (stream)
        fclose(stream);
    else
        close(output[0]);
    if (wait_command(pid) < 0 || !json_is_object(info)) {
        json_decref(info);
        return NULL;
    }
    return info;
}

int lv_qcow2_delete_snapshot(const char *path, const char *name)
{
    char *const argv[] = {
        "qemu-img", "snapshot", "-d", (char *)name, "--", (char *)path, NULL
    };
    pid_t pid;
    if (posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ) != 0)
        return -1;
    return wait_command(pid);
}

static char *parent_directory(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash == path ? strdup("/") : strndup(path, (size_t)(slash - path));
}

static const char *image_format(const char *value)
{
    if (str_eq(value, "qcow2"))
        return "qcow2";
    if (str_eq(value, "raw"))
        return "raw";
    return NULL;
}

static int add_image(storage_t *storage, const char *path, const char *format,
                     bool owned, bool firmware, bool optional, unsigned depth, size_t *index)
{
    if (!path || path[0] != '/' || depth >= MAX_BACKING_DEPTH)
        return fail(storage, "Storage must use a finite chain of local files");

    struct stat st = {0};
    int status = lstat(path, &st);
    bool missing = status < 0 && errno == ENOENT && optional;
    if (!missing && (status < 0 || !S_ISREG(st.st_mode)))
        return fail(storage, "Storage must be an accessible regular file: %s", path);

    char *canonical = missing ? strdup(path) : realpath(path, NULL);
    if (!canonical)
        return fail(storage, "Cannot resolve storage path: %s", path);

    for (size_t i = 0; i < storage->count; i++) {
        image_t *image = &storage->images[i];
        if (!str_eq(image->source, canonical) &&
            (missing || image->missing || !same_file(&image->stat, &st)))
            continue;
        if (!str_eq(image->source, canonical) || !str_eq(image->format, format) ||
            image->firmware != firmware || image->missing != missing ||
            (!missing && !same_file(&image->stat, &st))) {
            free(canonical);
            return fail(storage, "Conflicting storage references: %s", path);
        }
        free(canonical);
        image->owned |= owned;
        *index = i;
        return 0;
    }

    if (storage->count == storage->capacity) {
        size_t capacity = storage->capacity ? storage->capacity * 2 : 16;
        image_t *images = realloc(storage->images, capacity * sizeof(*images));
        if (!images) {
            free(canonical);
            return fail(storage, "Out of memory while building the VM storage list");
        }
        storage->images = images;
        storage->capacity = capacity;
    }

    size_t i = storage->count++;
    storage->images[i] = (image_t){
        .source = canonical, .format = format, .backing = SIZE_MAX,
        .stat = st, .owned = owned, .firmware = firmware, .missing = missing
    };
    *index = i;
    if (missing || !str_eq(format, "qcow2"))
        return 0;

    json_t *info = lv_qcow2_info(canonical, 1);
    if (!info)
        return fail(storage, "Cannot read qcow2 metadata for %s. Check qemu-img and file access.", path);

    json_t *specific = json_object_get(json_object_get(info, "format-specific"), "data");
    const char *backing = json_string_value(json_object_get(info, "backing-filename"));
    int rc = 0;
    if (json_object_get(specific, "data-file") || json_is_true(json_object_get(info, "encrypted"))) {
        rc = fail(storage, "Encrypted qcow2 and separate qcow2 data files are unsupported: %s", path);
    } else if (backing) {
        const char *backing_format = image_format(
            json_string_value(json_object_get(info, "backing-filename-format")));
        if (!backing_format || (backing[0] != '/' && strchr(backing, ':'))) {
            rc = fail(storage, "Backing files must be local raw or qcow2 with a declared format: %s", path);
        } else {
            char *directory = parent_directory(canonical);
            char *full_path = backing[0] == '/' ? strdup(backing)
                            : directory ? str_fmt("%s/%s", directory, backing) : NULL;
            size_t parent;
            rc = add_image(storage, full_path, backing_format, false, firmware, false,
                           depth + 1, &parent);
            if (rc == 0) {
                for (size_t p = parent; p != SIZE_MAX; p = storage->images[p].backing) {
                    if (p == i) {
                        rc = fail(storage, "Cyclic qcow2 backing chain: %s", path);
                        break;
                    }
                }
                if (rc == 0)
                    storage->images[i].backing = parent;
                if (rc == 0 && !(storage->images[i].backing_file = strdup(backing)))
                    rc = fail(storage, "Cannot record the backing filename: %s", canonical);
            }
            free(full_path);
            free(directory);
        }
    }
    json_decref(info);
    return rc;
}

static int storage_reference(storage_t *storage, xmlNodePtr node, const char *attribute,
                             const char *format, bool firmware, bool optional, bool rewrite,
                             size_t *index)
{
    xmlChar *path = attribute ? xmlGetProp(node, BAD_CAST attribute) : xmlNodeGetContent(node);
    int result = add_image(storage, (const char *)path, format, true, firmware, optional, 0, index);
    if (result == 0 && rewrite) {
        const char *destination = storage->images[*index].destination;
        if (attribute) {
            if (!xmlSetProp(node, BAD_CAST attribute, BAD_CAST destination))
                result = fail(storage, "Cannot update storage path in VM XML");
        } else {
            /* Setting text with xmlNodeSetContent would parse ampersands. */
            xmlNodePtr old;
            while ((old = node->children) != NULL) {
                xmlUnlinkNode(old);
                xmlFreeNode(old);
            }
            xmlNodePtr text = xmlNewText(BAD_CAST destination);
            if (!text || !xmlAddChild(node, text))
                result = fail(storage, "Cannot update storage path in VM XML");
        }
    }
    xmlFree(path);
    return result;
}

static int disk_reference(storage_t *storage, xmlNodePtr disk, xmlNodePtr format_node,
                          const char *format_property, bool optional, bool rewrite, size_t *index)
{
    xmlNodePtr source = child(disk, "source");
    xmlChar *type = format_node ? xmlGetProp(format_node, BAD_CAST format_property) : NULL;
    const char *format = image_format((const char *)type);
    xmlFree(type);

    if (!property_is(disk, "type", "file") || !source || !format ||
        child(source, "dataStore") || child(source, "encryption") || child(disk, "encryption"))
        return fail(storage, "VM disks must be local, unencrypted raw or qcow2 files");

    if (storage_reference(storage, source, "file", format, false, optional, rewrite, index) < 0)
        return -1;

    /* The file header is what QEMU actually uses. Drop explicit XML chains
     * on the clone so libvirt rebuilds them from the relocated images. */
    xmlNodePtr backing = child(disk, "backingStore");
    size_t base = storage->images[*index].backing;
    for (xmlNodePtr store = backing; store && child(store, "source");
         store = child(store, "backingStore")) {
        xmlChar *file = xmlGetProp(child(store, "source"), BAD_CAST "file");
        char *resolved = file ? realpath((const char *)file, NULL) : NULL;
        bool matches = base != SIZE_MAX && str_eq(resolved, storage->images[base].source);
        xmlFree(file);
        free(resolved);
        if (!matches)
            return fail(storage, "The VM XML backing path differs from the qcow2 file header");
        base = storage->images[base].backing;
    }
    if (rewrite && backing) {
        xmlUnlinkNode(backing);
        xmlFreeNode(backing);
    }
    return 0;
}

static int domain_storage(storage_t *storage, xmlNodePtr domain, bool current, bool rewrite)
{
    if (!domain)
        return 0;

    xmlNodePtr os = child(domain, "os");
    if (child(os, "varstore"))
        return fail(storage, "This UEFI variable storage format is unsupported");
    xmlNodePtr nvram = child(os, "nvram");
    if (nvram) {
        xmlNodePtr source = child(nvram, "source");
        if (source && !property_is(nvram, "type", "file"))
            return fail(storage, "UEFI variables must be stored in a local file");
        const char *format = property_is(nvram, "format", "qcow2") ? "qcow2" : "raw";
        size_t index;
        if (storage_reference(storage, source ? source : nvram, source ? "file" : NULL,
                              format, true, false, rewrite, &index) < 0)
            return -1;
        if (storage->images[index].backing != SIZE_MAX)
            return fail(storage, "UEFI variable files with backing chains are unsupported");
    }

    xmlNodePtr devices = child(domain, "devices");
    for (xmlNodePtr disk = devices ? devices->children : NULL; disk; disk = disk->next) {
        if (!is_element(disk, "disk") || child(disk, "readonly") ||
            property_is(disk, "device", "cdrom"))
            continue;
        if (!property_is(disk, "device", "disk"))
            return fail(storage, "This writable disk device is unsupported");
        if (child(disk, "shareable"))
            return fail(storage, "VMs with shareable writable disks are unsupported");

        size_t index;
        if (disk_reference(storage, disk, child(disk, "driver"), "type", false, rewrite, &index) < 0)
            return -1;
        if (current && storage->first_disk == SIZE_MAX)
            storage->first_disk = index;
    }
    return 0;
}

static int snapshot_disks(storage_t *storage, xmlNodePtr disks, bool rewrite)
{
    for (xmlNodePtr disk = disks ? disks->children : NULL; disk; disk = disk->next) {
        if (!is_element(disk, "disk") || !property_is(disk, "snapshot", "external"))
            continue;
        size_t index;
        /* Libvirt can remove an overlay when reverting away from it while
         * retaining the snapshot and the disk state in its previous chain. */
        if (disk_reference(storage, disk, child(disk, "driver"), "type", true, rewrite, &index) < 0)
            return -1;
    }
    return 0;
}

static int snapshot_storage(storage_t *storage, xmlNodePtr snapshot, bool clone, bool rewrite)
{
    xmlNodePtr memory = child(snapshot, "memory");
    if (property_is(memory, "snapshot", "external")) {
        if (clone)
            return fail(storage, "Cloning snapshots with separate RAM save files is unsupported");
        size_t index;
        if (storage_reference(storage, memory, "file", NULL, false, true, false, &index) < 0)
            return -1;
    }

    for (size_t i = 0; i < sizeof(snapshot_disk_tags) / sizeof(snapshot_disk_tags[0]); i++)
        if (snapshot_disks(storage, child(snapshot, snapshot_disk_tags[i]), rewrite) < 0)
            return -1;
    for (size_t i = 0; i < sizeof(snapshot_domain_tags) / sizeof(snapshot_domain_tags[0]); i++) {
        xmlNodePtr domain = child(snapshot, snapshot_domain_tags[i]);
        if (domain_storage(storage, domain, false, rewrite) < 0)
            return -1;
    }
    return 0;
}

static int check_shut_off(storage_t *storage, virDomainPtr domain)
{
    int state;
    if (virDomainGetState(domain, &state, NULL, 0) < 0)
        return libvirt_failed(storage, "Cannot read VM state");
    if (state != VIR_DOMAIN_SHUTOFF)
        return fail(storage, "Shut down the VM before changing its storage.");
    return 0;
}

static int load_snapshots(storage_t *storage, virDomainPtr domain)
{
    virDomainSnapshotPtr *snapshots = NULL;
    int count = virDomainListAllSnapshots(domain, &snapshots, VIR_DOMAIN_SNAPSHOT_LIST_TOPOLOGICAL);
    if (count < 0)
        return libvirt_failed(storage, "Cannot list VM snapshots");

    int rc = 0;
    storage->snapshots = calloc((size_t)count, sizeof(*storage->snapshots));
    if (count && !storage->snapshots)
        rc = fail(storage, "Out of memory while reading VM snapshots");
    else
        storage->snapshot_count = count;

    for (int i = 0; i < count; i++) {
        if (rc == 0) {
            snapshot_t *snapshot = &storage->snapshots[i];
            int current = virDomainSnapshotIsCurrent(snapshots[i], 0);
            snapshot->xml = parse_xml(virDomainSnapshotGetXMLDesc(
                snapshots[i], VIR_DOMAIN_SNAPSHOT_XML_SECURE));
            if (current < 0 || !snapshot->xml)
                rc = fail(storage, "Cannot read snapshot %s", virDomainSnapshotGetName(snapshots[i]));
            else
                snapshot->current = current == 1;
        }
        virDomainSnapshotFree(snapshots[i]);
    }
    free(snapshots);
    return rc;
}

static int load_domain(storage_t *storage, virDomainPtr domain)
{
    storage->domain = parse_xml(virDomainGetXMLDesc(domain, VIR_DOMAIN_XML_INACTIVE |
                                                           VIR_DOMAIN_XML_SECURE));
    return storage->domain ? 0 : libvirt_failed(storage, "Cannot read VM XML");
}

static int load_storage(storage_t *storage, virDomainPtr domain, bool clone)
{
    char *uri = virConnectGetURI(storage->connection);
    bool local = str_eq(uri, "qemu:///system") || str_eq(uri, "qemu:///session");
    free(uri);
    if (!local)
        return fail(storage, "VM storage operations require a local QEMU connection");

    if (virDomainIsPersistent(domain) != 1)
        return fail(storage, "VM storage operations require a persistent libvirt VM");

    if (check_shut_off(storage, domain) < 0)
        return -1;

    if (clone && virDomainHasManagedSaveImage(domain, 0) != 0)
        return fail(storage, "Resume the VM's managed save and shut down the guest before cloning");

    if (load_domain(storage, domain) < 0)
        return -1;

    xmlNodePtr root = xmlDocGetRootElement(storage->domain);
    if (domain_storage(storage, root, true, false) < 0)
        return -1;
    if (clone && storage->first_disk == SIZE_MAX)
        return fail(storage, "The VM has no writable file-backed disk");
    if (load_snapshots(storage, domain) < 0)
        return -1;
    for (int i = 0; i < storage->snapshot_count; i++) {
        xmlNodePtr snapshot = xmlDocGetRootElement(storage->snapshots[i].xml);
        if (snapshot_storage(storage, snapshot, clone, false) < 0)
            return -1;
    }
    return 0;
}

static void free_storage(storage_t *storage)
{
    for (size_t i = 0; i < storage->count; i++) {
        free(storage->images[i].source);
        free(storage->images[i].destination);
        free(storage->images[i].backing_file);
    }
    free(storage->images);
    for (int i = 0; i < storage->snapshot_count; i++)
        xmlFreeDoc(storage->snapshots[i].xml);
    free(storage->snapshots);
    xmlFreeDoc(storage->domain);
    free(storage->directory);
    free(storage->export_inventory);
    json_decref(storage->macs);
}

static bool domain_has_tpm(xmlNodePtr domain)
{
    return child(child(domain, "devices"), "tpm") != NULL;
}

static bool snapshots_have_tpm(const storage_t *storage)
{
    for (int i = 0; i < storage->snapshot_count; i++) {
        xmlNodePtr snapshot = xmlDocGetRootElement(storage->snapshots[i].xml);
        for (size_t j = 0; j < sizeof(snapshot_domain_tags) / sizeof(snapshot_domain_tags[0]); j++)
            if (domain_has_tpm(child(snapshot, snapshot_domain_tags[j])))
                return true;
    }
    return false;
}

int lv_storage_has_tpm(virDomainPtr domain, char *error, size_t size)
{
    storage_t storage = {.error = error, .error_size = size};
    int rc = load_domain(&storage, domain);
    if (rc == 0) {
        if (domain_has_tpm(xmlDocGetRootElement(storage.domain)))
            rc = 1;
        else if (load_snapshots(&storage, domain) < 0)
            rc = -1;
        else
            rc = snapshots_have_tpm(&storage);
    }
    free_storage(&storage);
    return rc;
}

static int clone_identity(storage_t *storage, xmlNodePtr domain, const char *name)
{
    if (!domain)
        return 0;

    xmlNodePtr name_node = child(domain, "name");
    xmlNodePtr uuid = child(domain, "uuid");
    if (!name_node || !uuid)
        return fail(storage, "Snapshot is missing its VM identity");

    xmlNodeSetContent(name_node, BAD_CAST name);
    xmlNodeSetContent(uuid, BAD_CAST storage->uuid);

    xmlNodePtr genid = child(domain, "genid");
    if (genid)
        xmlNodeSetContent(genid, BAD_CAST storage->uuid);

    xmlNodePtr system = child(child(domain, "sysinfo"), "system");
    for (xmlNodePtr entry = system ? system->children : NULL; entry; entry = entry->next)
        if (is_element(entry, "entry") && property_is(entry, "name", "uuid"))
            xmlNodeSetContent(entry, BAD_CAST storage->uuid);

    xmlNodePtr devices = child(domain, "devices");
    for (xmlNodePtr iface = devices ? devices->children : NULL; iface; iface = iface->next) {
        if (!is_element(iface, "interface"))
            continue;

        xmlNodePtr mac = child(iface, "mac");
        if (!mac)
            continue;
        xmlChar *old = xmlGetProp(mac, BAD_CAST "address");
        if (!old)
            return fail(storage, "Network interface is missing its MAC address");

        const char *key = (const char *)old;
        const char *replacement = json_string_value(json_object_get(storage->macs, key));
        if (!replacement) {
            unsigned char bytes[5];
            char address[18];
            if (random_bytes(bytes, sizeof(bytes)) < 0) {
                xmlFree(old);
                return fail(storage, "Cannot generate a MAC address");
            }
            snprintf(address, sizeof(address), "02:%02x:%02x:%02x:%02x:%02x",
                     bytes[0], bytes[1], bytes[2], bytes[3], bytes[4]);
            if (json_object_set_new(storage->macs, key, json_string(address)) < 0) {
                xmlFree(old);
                return fail(storage, "Cannot record a cloned MAC address");
            }
            replacement = json_string_value(json_object_get(storage->macs, key));
        }
        xmlFree(old);
        if (!xmlSetProp(mac, BAD_CAST "address", BAD_CAST replacement))
            return fail(storage, "Cannot update a cloned MAC address");
    }
    return 0;
}

static xmlNodePtr clone_metadata(xmlNodePtr domain)
{
    xmlNodePtr metadata = child(domain, "metadata");
    for (xmlNodePtr node = metadata ? metadata->children : NULL; node; node = node->next)
        if (node->type == XML_ELEMENT_NODE && node->ns &&
            xmlStrEqual(node->ns->href, BAD_CAST STORAGE_NS) &&
            xmlStrEqual(node->name, BAD_CAST "storage"))
            return node;
    return NULL;
}

/* Backing-only templates may be shared outside libvirt. A clone's marker
 * identifies the private backing copies it created alongside its first disk. */
static int mark_clone_backing(storage_t *storage, xmlNodePtr domain)
{
    xmlNodePtr marker = clone_metadata(domain);
    if (marker) {
        xmlUnlinkNode(marker);
        xmlFreeNode(marker);
    }

    xmlNodePtr metadata = child(domain, "metadata");
    if (!metadata)
        metadata = xmlNewChild(domain, NULL, BAD_CAST "metadata", NULL);
    marker = metadata ? xmlNewChild(metadata, NULL, BAD_CAST "storage", NULL) : NULL;
    xmlNsPtr ns = marker ? xmlNewNs(marker, BAD_CAST STORAGE_NS, BAD_CAST "qswm") : NULL;
    if (!ns)
        return fail(storage, "Cannot record private clone storage");

    xmlSetNs(marker, ns);
    if (storage->export_inventory &&
        !xmlNewTextChild(marker, ns, BAD_CAST "exports", BAD_CAST storage->export_inventory))
        return fail(storage, "Cannot record private clone exports");
    for (size_t i = 0; i < storage->count; i++) {
        image_t *image = &storage->images[i];
        const char *filename = strrchr(image->destination, '/') + 1;
        if (!image->owned && !xmlNewChild(marker, ns, BAD_CAST "file", BAD_CAST filename))
            return fail(storage, "Cannot record private clone backing files");
    }
    return 0;
}

static void load_clone_backing(storage_t *storage)
{
    if (storage->first_disk == SIZE_MAX)
        return;

    xmlNodePtr marker = clone_metadata(xmlDocGetRootElement(storage->domain));
    char *directory = parent_directory(storage->images[storage->first_disk].source);
    if (!marker || !directory) {
        free(directory);
        return;
    }

    for (size_t i = 0; i < storage->count; i++) {
        image_t *image = &storage->images[i];
        const char *filename = strrchr(image->source, '/');
        if ((size_t)(filename - image->source) != strlen(directory) ||
            strncmp(image->source, directory, strlen(directory)) != 0)
            continue;
        for (xmlNodePtr node = marker->children; node; node = node->next) {
            if (node->type != XML_ELEMENT_NODE || node->ns != marker->ns ||
                !xmlStrEqual(node->name, BAD_CAST "file"))
                continue;
            xmlChar *value = xmlNodeGetContent(node);
            image->owned |= xmlStrEqual(value, BAD_CAST (filename + 1));
            xmlFree(value);
        }
    }
    free(directory);
}

static char *source_vm_directory(const storage_t *storage, const char *source_name)
{
    /* The first disk can be an overlay outside the directory with the VM's
     * original disk and exported definition. */
    char *definition = strchr(source_name, '/') ? NULL : str_fmt("%s.xml", source_name);
    char *definition_directory = NULL;
    for (size_t i = storage->first_disk; i != SIZE_MAX; i = storage->images[i].backing) {
        char *directory = parent_directory(storage->images[i].source);
        if (!directory)
            break;
        if (str_eq(strrchr(directory, '/') + 1, source_name)) {
            free(definition);
            free(definition_directory);
            return directory;
        }
        char *path = definition && !definition_directory ? str_fmt("%s/%s", directory, definition)
                                                         : NULL;
        struct stat stat;
        if (path && lstat(path, &stat) == 0 && S_ISREG(stat.st_mode))
            definition_directory = directory;
        else
            free(directory);
        free(path);
    }
    free(definition);
    return definition_directory ? definition_directory
                                : parent_directory(storage->images[storage->first_disk].source);
}

static int assign_destinations(storage_t *storage, const char *source_name,
                               const char *source_directory, const char *name, const char *clone_root)
{
    char *parent;
    if (*clone_root)
        parent = realpath(clone_root, NULL);
    else if (str_eq(strrchr(source_directory, '/') + 1, source_name))
        parent = parent_directory(source_directory);
    else
        parent = parent_directory(storage->images[storage->first_disk].source);
    if (*clone_root && !str_eq(parent, clone_root)) {
        free(parent);
        return fail(storage, "The selected clone location changed. Choose the folder again.");
    }
#ifdef __linux__
    struct statfs fs;
    if (parent && statfs(parent, &fs) < 0) {
        free(parent);
        return fail(storage, "Cannot inspect the clone filesystem: %s", strerror(errno));
    }
    storage->mount_permissions = parent && fs.f_type == EXFAT_SUPER_MAGIC;
#endif
    storage->directory = parent ? str_fmt("%s%s%s", parent, str_eq(parent, "/") ? "" : "/", name)
                                : NULL;
    free(parent);
    if (!storage->directory)
        return fail(storage, "Cannot allocate a clone directory path");

    for (size_t i = 0; i < storage->count; i++) {
        image_t *image = &storage->images[i];
        image->destination = str_fmt("%s/%zu.%s", storage->directory, i + 1, image->format);
        if (!image->destination)
            return fail(storage, "Cannot allocate clone file paths");
    }
    return 0;
}

static int copy_contents(storage_t *storage, int from, int to, off_t size)
{
#ifdef FICLONE
    if (ioctl(to, FICLONE, from) == 0)
        return 0;
#endif

    unsigned char buffer[65536];
    const unsigned char zeros[sizeof(buffer)] = {0};
    for (off_t offset = 0; offset < size;) {
#ifdef SEEK_DATA
        off_t data = lseek(from, offset, SEEK_DATA);
        if (data < 0 && errno == ENXIO)
            break;
        if (data > offset) {
            offset = data;
            if (offset >= size)
                break;
        }
#endif
        size_t length = size - offset < (off_t)sizeof(buffer)
                      ? (size_t)(size - offset) : sizeof(buffer);
        ssize_t count = pread(from, buffer, length, offset);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0) {
            if (count == 0)
                errno = EIO;
            return -1;
        }

        if (memcmp(buffer, zeros, (size_t)count) != 0) {
            for (ssize_t written = 0; written < count;) {
                ssize_t n = pwrite(to, buffer + written, (size_t)(count - written),
                                   offset + written);
                if (n < 0 && errno == EINTR)
                    continue;
                if (n <= 0) {
                    if (n == 0)
                        errno = EIO;
                    return -1;
                }
                written += n;
            }
            storage->bytes_written += (uint64_t)count;
            if (storage->progress)
                storage->progress(VM_CLONE_COPYING, storage->bytes_written);
        }
        offset += count;
    }
    return ftruncate(to, size);
}

static int apply_permissions(storage_t *storage, int fd, const struct stat *reference)
{
    /* exFAT assigns ownership and permissions from the mount options. */
    if (storage->mount_permissions)
        return 0;
    if (geteuid() == 0 && fchown(fd, reference->st_uid, reference->st_gid) < 0)
        return -1;
    return fchmod(fd, reference->st_mode & 0777);
}

static int copy_image(storage_t *storage, image_t *image)
{
    int from = open(image->source, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (from < 0)
        return fail(storage, "Cannot open %s: %s", image->source, strerror(errno));

    struct stat stat;
    int rc = 0;
    if (fstat(from, &stat) < 0 || !unchanged(&stat, &image->stat)) {
        rc = fail(storage, "Source storage changed while preparing the clone: %s", image->source);
        goto done;
    }

    int to = open(image->destination, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (to < 0) {
        rc = fail(storage, "Cannot create %s: %s", image->destination, strerror(errno));
        goto done;
    }
    image->created = true;
    if (storage->progress)
        storage->progress(VM_CLONE_COPYING, storage->bytes_written);
    if (copy_contents(storage, from, to, stat.st_size) < 0 ||
        apply_permissions(storage, to, &stat) < 0) {
        rc = fail(storage, "Cannot copy %s: %s", image->source, strerror(errno));
    } else {
        if (storage->progress)
            storage->progress(VM_CLONE_SYNCING, storage->bytes_written);
        if (fsync(to) < 0)
            rc = fail(storage, "Cannot sync %s: %s", image->destination, strerror(errno));
        else if (fstat(from, &stat) < 0 || !unchanged(&stat, &image->stat))
            rc = fail(storage, "Source storage changed during the clone: %s", image->source);
    }
    if (close(to) < 0 && rc == 0)
        rc = fail(storage, "Cannot close %s: %s", image->destination, strerror(errno));
done:
    close(from);
    return rc;
}

static int set_backing_file(const char *path, const char *format, const char *backing)
{
    char *const argv[] = {
        "qemu-img", "rebase", "-u", "-f", "qcow2", "-F", (char *)format,
        "-b", (char *)backing, (char *)path, NULL
    };
    pid_t pid;
    if (posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ) != 0 || wait_command(pid) < 0)
        return -1;

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int result = fsync(fd);
    close(fd);
    return result;
}

static int relink_backing(storage_t *storage, image_t *image)
{
    if (image->backing == SIZE_MAX)
        return 0;

    image_t *base = &storage->images[image->backing];
    /* The new backing file is a byte-for-byte copy. Only change the header
     * reference and leave guest data and internal snapshots intact. */
    return set_backing_file(image->destination, base->format, strrchr(base->destination, '/') + 1) < 0
        ? fail(storage, "Cannot relink the clone's backing file for %s", image->source) : 0;
}

static unsigned int undefine_flags(xmlNodePtr root)
{
    unsigned int flags = VIR_DOMAIN_UNDEFINE_MANAGED_SAVE |
                         VIR_DOMAIN_UNDEFINE_SNAPSHOTS_METADATA |
                         VIR_DOMAIN_UNDEFINE_CHECKPOINTS_METADATA;
    if (child(child(root, "os"), "nvram"))
        flags |= VIR_DOMAIN_UNDEFINE_KEEP_NVRAM;
    xmlNodePtr backend = child(child(child(root, "devices"), "tpm"), "backend");
    if (property_is(backend, "type", "emulator"))
        flags |= child(backend, "source") ? VIR_DOMAIN_UNDEFINE_KEEP_TPM : VIR_DOMAIN_UNDEFINE_TPM;
    return flags;
}

static int name_available(storage_t *storage, const char *name)
{
    virDomainPtr existing = virDomainLookupByName(storage->connection, name);
    if (existing) {
        virDomainFree(existing);
        return fail(storage, "A VM named %s already exists", name);
    }
    const virError *error = virGetLastError();
    if (!error || error->code != VIR_ERR_NO_DOMAIN)
        return libvirt_failed(storage, "Cannot verify the destination VM name");
    virResetLastError();
    return 0;
}

static bool valid_name(const char *name)
{
    if (!name || !*name || strlen(name) > 128 || name[0] == '.' || name[0] == '-')
        return false;
    return strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") ==
           strlen(name);
}

static bool xml_export_name(const char *name)
{
    const char *extension = name ? strrchr(name, '.') : NULL;
    return extension && extension != name && str_eq(extension, ".xml") && !strchr(name, '/');
}

/* Record the exports in libvirt when the volume cannot protect their manifest. */
static int record_export_inventory(storage_t *storage, const char *name)
{
    char *domain_file = str_fmt("%s.xml", name);
    json_t *manifest = domain_file ? json_pack("{s:s, s:s, s:s, s:[]}",
                          "uuid", storage->uuid, "domain", domain_file,
                          "directory", storage->directory, "files") : NULL;
    free(domain_file);
    if (!manifest)
        return fail(storage, "Cannot allocate clone export metadata");
    json_t *files = json_object_get(manifest, "files");
    for (int i = 0; i < storage->snapshot_count; i++) {
        snapshot_t *snapshot = &storage->snapshots[i];
        xmlChar *id = xmlNodeGetContent(child(xmlDocGetRootElement(snapshot->xml), "name"));
        char *filename = id && *id ? str_fmt("%s.xml", id) : NULL;
        bool added = xml_export_name(filename) &&
                     json_array_append_new(files, json_string(filename)) == 0 &&
                     (!snapshot->current || json_array_append_new(files, json_string("current")) == 0);
        xmlFree(id);
        free(filename);
        if (!added) {
            json_decref(manifest);
            return fail(storage, "Cannot name a cloned snapshot export");
        }
    }
    storage->export_inventory = json_dumps(manifest, JSON_COMPACT);
    json_decref(manifest);
    return storage->export_inventory ? 0 : fail(storage, "Cannot serialize clone export metadata");
}

static int write_export(storage_t *storage, int directory, const char *name,
                        const char *data, const struct stat *permissions)
{
    int fd = openat(directory, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return fail(storage, "Cannot create clone export %s: %s", name, strerror(errno));

    FILE *file = fdopen(fd, "wb");
    int rc = 0;
    if (!file) {
        rc = fail(storage, "Cannot open clone export %s: %s", name, strerror(errno));
        close(fd);
    } else {
        if (fputs(data, file) == EOF || fflush(file) < 0 ||
            apply_permissions(storage, fd, permissions) < 0 || fsync(fd) < 0)
            rc = fail(storage, "Cannot write clone export %s: %s", name, strerror(errno));
        if (fclose(file) < 0 && rc == 0)
            rc = fail(storage, "Cannot close clone export %s: %s", name, strerror(errno));
    }
    if (rc < 0)
        unlinkat(directory, name, 0);
    return rc;
}

static struct stat export_permissions(int directory, const char *name)
{
    struct stat stat;
    if (directory >= 0 && name && fstatat(directory, name, &stat, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISREG(stat.st_mode))
        return stat;
    return (struct stat){.st_uid = geteuid(), .st_gid = getegid(), .st_mode = 0644};
}

static int unlink_export(int directory, const char *name)
{
    return unlinkat(directory, name, 0) == 0 || errno == ENOENT ? 0 : -1;
}

/* The manifest records the files created for the one-time export. Snapshot
 * changes and user-added files must not affect which exports we own. */
static int remove_export_files(int directory, int snapshots, const char *domain_file,
                               json_t *files)
{
    size_t index;
    json_t *entry;
    int rc = unlink_export(directory, domain_file);
    json_array_foreach(files, index, entry) {
        const char *name = json_string_value(entry);
        if ((xml_export_name(name) || str_eq(name, "current")) && unlink_export(snapshots, name) < 0)
            rc = -1;
    }
    if (rc == 0)
        rc = unlink_export(snapshots, EXPORT_MANIFEST);
    if (rc == 0)
        unlinkat(directory, "snapshots", AT_REMOVEDIR); /* Keep user-added files. */
    return rc;
}

static int export_clone(storage_t *storage, virDomainPtr clone, const char *source_name,
                        int source_directory, const struct stat *directory_mode)
{
    char *domain_file = str_fmt("%s.xml", virDomainGetName(clone));
    char *source_domain_file = strchr(source_name, '/') ? NULL : str_fmt("%s.xml", source_name);
    json_t *manifest = domain_file ? json_pack("{s:s, s:s, s:[]}",
                          "uuid", storage->uuid, "domain", domain_file, "files") : NULL;
    int source_snapshots = source_directory < 0 ? -1
                         : openat(source_directory, "snapshots",
                                  O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    int directory = -1, snapshots = -1, rc = -1;
    bool created = false;
    json_t *files = json_object_get(manifest, "files");
    if (!manifest) {
        fail(storage, "Cannot allocate clone export metadata");
        goto done;
    }
    directory = open(storage->directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory < 0 || mkdirat(directory, "snapshots", 0700) < 0) {
        fail(storage, "Cannot create the clone's snapshots directory: %s", strerror(errno));
        goto done;
    }
    created = true;
    snapshots = openat(directory, "snapshots", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (snapshots < 0) {
        fail(storage, "Cannot open the clone's snapshots directory: %s", strerror(errno));
        goto done;
    }
    /* Use libvirt's public XML for exports that may be readable by other users. */
    struct stat domain_mode = export_permissions(source_directory, source_domain_file);
    char *domain_xml = virDomainGetXMLDesc(clone, VIR_DOMAIN_XML_INACTIVE);
    if (!domain_xml) {
        libvirt_failed(storage, "Cannot read cloned VM XML for export");
        goto done;
    }
    int status = write_export(storage, directory, domain_file, domain_xml, &domain_mode);
    free(domain_xml);
    if (status < 0)
        goto done;

    for (int i = 0; i < storage->snapshot_count; i++) {
        snapshot_t *snapshot = &storage->snapshots[i];
        xmlChar *id = xmlNodeGetContent(child(xmlDocGetRootElement(snapshot->xml), "name"));
        char *filename = id && *id ? str_fmt("%s.xml", id) : NULL;
        char *current = id && snapshot->current ? str_fmt("%s\n", id) : NULL;
        status = -1;
        if (!xml_export_name(filename) || (snapshot->current && !current) ||
            json_array_append_new(files, json_string(filename)) < 0 ||
            (current && json_array_append_new(files, json_string("current")) < 0)) {
            fail(storage, "Cannot name a cloned snapshot export");
        } else {
            virDomainSnapshotPtr exported = virDomainSnapshotLookupByName(clone, (const char *)id, 0);
            char *xml = exported ? virDomainSnapshotGetXMLDesc(exported, 0) : NULL;
            if (!xml) {
                libvirt_failed(storage, "Cannot read cloned snapshot XML for export");
            } else {
                struct stat snapshot_mode = export_permissions(source_snapshots, filename);
                status = write_export(storage, snapshots, filename, xml, &snapshot_mode);
                if (status == 0 && current) {
                    struct stat current_mode = export_permissions(source_snapshots, "current");
                    status = write_export(storage, snapshots, "current", current, &current_mode);
                }
            }
            free(xml);
            if (exported)
                virDomainSnapshotFree(exported);
        }
        xmlFree(id);
        free(current);
        free(filename);
        if (status < 0)
            goto done;
    }

    char *inventory = json_dumps(manifest, JSON_COMPACT);
    struct stat manifest_mode = {.st_uid = geteuid(), .st_gid = getegid(), .st_mode = 0600};
    rc = inventory ? write_export(storage, snapshots, EXPORT_MANIFEST, inventory, &manifest_mode)
                   : fail(storage, "Cannot serialize clone export metadata");
    free(inventory);
    if (rc == 0) {
        struct stat snapshot_directory_mode = {
            .st_uid = geteuid(), .st_gid = getegid(), .st_mode = 0755
        };
        if ((source_snapshots >= 0 && fstat(source_snapshots, &snapshot_directory_mode) < 0) ||
            apply_permissions(storage, snapshots, &snapshot_directory_mode) < 0)
            rc = fail(storage, "Cannot set permissions on the clone's snapshots directory: %s",
                      strerror(errno));
    }
    if (rc == 0 && apply_permissions(storage, directory, directory_mode) < 0)
        rc = fail(storage, "Cannot set permissions on %s: %s", storage->directory, strerror(errno));
done:
    if (snapshots >= 0) {
        if (rc < 0)
            remove_export_files(directory, snapshots, domain_file, files);
        close(snapshots);
    } else if (created) {
        unlinkat(directory, "snapshots", AT_REMOVEDIR);
    }
    if (directory >= 0)
        close(directory);
    if (source_snapshots >= 0)
        close(source_snapshots);
    json_decref(manifest);
    free(source_domain_file);
    free(domain_file);
    return rc;
}

static int delete_clone_exports(int folder, const char *directory, const char *uuid, const char *inventory)
{
    int rc = 0;
    int snapshots = openat(folder, "snapshots", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (snapshots >= 0) {
        json_t *manifest = NULL;
        if (inventory) {
            manifest = json_loads(inventory, JSON_REJECT_DUPLICATES, NULL);
        } else {
            int fd = openat(snapshots, EXPORT_MANIFEST, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (fd >= 0) {
                struct stat stat;
                if (fstat(fd, &stat) == 0 && S_ISREG(stat.st_mode) &&
                    stat.st_uid == geteuid() && !(stat.st_mode & 022))
                    manifest = json_loadfd(fd, JSON_REJECT_DUPLICATES, NULL);
                close(fd);
            } else if (errno != ENOENT) {
                rc = -1;
            }
        }
        const char *id = json_string_value(json_object_get(manifest, "uuid"));
        const char *domain_file = json_string_value(json_object_get(manifest, "domain"));
        const char *export_directory = json_string_value(json_object_get(manifest, "directory"));
        json_t *files = json_object_get(manifest, "files");
        if ((!inventory || str_eq(export_directory, directory)) &&
            str_eq(id, uuid) && xml_export_name(domain_file) && json_is_array(files))
            rc = remove_export_files(folder, snapshots, domain_file, files);
        json_decref(manifest);
        close(snapshots);
    } else if (errno != ENOENT && errno != ENOTDIR && errno != ELOOP) {
        rc = -1;
    }
    return rc;
}

static int open_regular_export(int directory, const char *name, struct stat *st)
{
    struct stat expected;
    if (fstatat(directory, name, &expected, AT_SYMLINK_NOFOLLOW) < 0 || !S_ISREG(expected.st_mode))
        return -1;
    int fd = openat(directory, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -1;
    if (fstat(fd, st) < 0 || !same_file(&expected, st)) {
        close(fd);
        return -1;
    }
    return fd;
}

static xmlDocPtr read_export_xml(int directory, const char *name, struct stat *st)
{
    int fd = open_regular_export(directory, name, st);
    if (fd < 0)
        return NULL;
    xmlDocPtr xml = xmlReadFd(fd, NULL, NULL, XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
    close(fd);
    if (xml && (xml->intSubset || xml->extSubset)) {
        xmlFreeDoc(xml);
        return NULL;
    }
    return xml;
}

static bool node_text_is(xmlNodePtr parent, const char *name, const char *expected)
{
    xmlChar *value = xmlNodeGetContent(child(parent, name));
    bool matches = xmlStrEqual(value, BAD_CAST expected);
    xmlFree(value);
    return matches;
}

static int unlink_verified_export(int directory, const char *name, const struct stat *original)
{
    struct stat st;
    if (fstatat(directory, name, &st, AT_SYMLINK_NOFOLLOW) < 0)
        return errno == ENOENT ? 0 : -1;
    return unchanged(original, &st) ? unlink_export(directory, name) : -1;
}

static int remove_snapshot_exports(int directory, const char *domain_file, const char *uuid)
{
    int fd = openat(directory, "snapshots", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT || errno == ENOTDIR || errno == ELOOP ? 0 : -1;
    DIR *snapshots = fdopendir(fd);
    if (!snapshots) {
        close(fd);
        return -1;
    }

    int rc = 0;
    struct stat current_stat;
    char current[PATH_MAX];
    int current_fd = open_regular_export(fd, "current", &current_stat);
    ssize_t current_size = current_fd < 0 ? -1 : read(current_fd, current, sizeof(current));
    if (current_fd >= 0)
        close(current_fd);
    if (current_size > 0 && current_size < (ssize_t)sizeof(current)) {
        if (current[current_size - 1] == '\n')
            current_size--;
        current[current_size] = '\0';
    } else {
        current[0] = '\0';
    }
    bool has_current = false;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(snapshots);
        if (!entry) {
            if (errno)
                rc = -1;
            break;
        }
        if (!xml_export_name(entry->d_name))
            continue;
        struct stat st;
        xmlDocPtr xml = read_export_xml(fd, entry->d_name, &st);
        xmlNodePtr snapshot = xmlDocGetRootElement(xml);
        if (is_element(snapshot, "domainsnapshot") && node_text_is(child(snapshot, "domain"), "uuid", uuid)) {
            has_current |= *current && node_text_is(snapshot, "name", current);
            if (unlink_verified_export(fd, entry->d_name, &st) < 0)
                rc = -1;
        }
        xmlFreeDoc(xml);
    }

    struct stat st;
    int manifest_fd = open_regular_export(fd, EXPORT_MANIFEST, &st);
    if (manifest_fd >= 0) {
        json_t *manifest = json_loadfd(manifest_fd, JSON_REJECT_DUPLICATES, NULL);
        close(manifest_fd);
        if (str_eq(json_string_value(json_object_get(manifest, "uuid")), uuid) &&
            str_eq(json_string_value(json_object_get(manifest, "domain")), domain_file) &&
            unlink_verified_export(fd, EXPORT_MANIFEST, &st) < 0)
            rc = -1;
        json_decref(manifest);
    }
    if (has_current && rc == 0 && unlink_verified_export(fd, "current", &current_stat) < 0)
        rc = -1;
    closedir(snapshots);
    if (rc == 0 && unlinkat(directory, "snapshots", AT_REMOVEDIR) < 0 &&
        errno != ENOENT && errno != ENOTEMPTY && errno != EEXIST)
        rc = -1;
    return rc;
}

static int cleanup_vm_directory(const char *path, const char *name, const char *uuid,
                                bool disk_directory, bool clone_directory, const char *inventory)
{
    int directory = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory < 0)
        return errno == ENOENT || errno == ENOTDIR || errno == ELOOP ? 0 : -1;
    char *filename = str_fmt("%s.xml", name);
    if (!filename) {
        close(directory);
        return -1;
    }

    /* Host backups can export a definition and snapshots independently of qswm. */
    struct stat definition_stat;
    xmlDocPtr xml = read_export_xml(directory, filename, &definition_stat);
    xmlNodePtr root = xmlDocGetRootElement(xml);
    bool matches = is_element(root, "domain") && node_text_is(root, "name", name) &&
                   node_text_is(root, "uuid", uuid);
    xmlFreeDoc(xml);
    int rc = clone_directory ? delete_clone_exports(directory, path, uuid, inventory) : 0;
    if (matches) {
        if (remove_snapshot_exports(directory, filename, uuid) < 0)
            rc = -1;
        if (unlink_verified_export(directory, filename, &definition_stat) < 0)
            rc = -1;
    }
    free(filename);

    bool dedicated = disk_directory && str_eq(strrchr(path, '/') + 1, name);
    if (rc == 0 && (matches || dedicated || clone_directory)) {
        struct stat opened, current;
        if (fstat(directory, &opened) < 0 || lstat(path, &current) < 0 || !same_file(&opened, &current))
            rc = -1;
        else if (rmdir(path) < 0 && errno != ENOENT && errno != ENOTEMPTY && errno != EEXIST)
            rc = -1;
    }
    close(directory);
    return rc;
}

static void remove_node(xmlNodePtr node)
{
    if (node) {
        xmlUnlinkNode(node);
        xmlFreeNode(node);
    }
}

static int rewrite_tpm(storage_t *storage, xmlNodePtr domain, vm_clone_tpm_t mode)
{
    xmlNodePtr devices = child(domain, "devices");
    for (xmlNodePtr node = devices ? devices->children : NULL; node;) {
        xmlNodePtr tpm = node;
        node = node->next;
        if (!is_element(tpm, "tpm"))
            continue;
        if (mode == VM_CLONE_TPM_NONE) {
            remove_node(tpm);
            continue;
        }
        if (mode != VM_CLONE_TPM_NEW)
            return fail(storage, "Choose New TPM or No TPM before cloning");

        xmlNodePtr backend = child(tpm, "backend");
        if (property_is(backend, "type", "emulator")) {
            /* Let libvirt allocate private state using the clone UUID. */
            remove_node(child(backend, "source"));
        } else {
            remove_node(backend);
            if (property_is(tpm, "model", "spapr-tpm-proxy"))
                xmlUnsetProp(tpm, BAD_CAST "model");
            backend = xmlNewChild(tpm, NULL, BAD_CAST "backend", NULL);
            if (!backend || !xmlNewProp(backend, BAD_CAST "type", BAD_CAST "emulator") ||
                !xmlNewProp(backend, BAD_CAST "version", BAD_CAST "2.0"))
                return fail(storage, "Cannot configure a new virtual TPM");
        }
    }
    return 0;
}

static int inherit_snapshot_label(xmlNodePtr snapshot, const char *source_uuid)
{
    xmlChar *description = xmlNodeGetContent(child(snapshot, "description"));
    json_t *labels = lv_snapshot_labels_read((const char *)description);
    const char *origin = json_string_value(json_object_get(labels, "label_origin"));
    int rc = 0;
    if (!origin || !*origin) {
        xmlChar *id = xmlNodeGetContent(child(snapshot, "name"));
        const char *name = labels ? json_string_value(json_object_get(labels, "name"))
                                  : (const char *)id;
        const char *note = labels ? json_string_value(json_object_get(labels, "description"))
                                  : (const char *)description;
        char *metadata = name ? lv_snapshot_labels_format(name, note, source_uuid) : NULL;
        rc = lv_snapshot_set_description(snapshot, metadata);
        free(metadata);
        xmlFree(id);
    }
    json_decref(labels);
    xmlFree(description);
    return rc;
}

static int rewrite_clone(storage_t *storage, const char *name, vm_clone_tpm_t tpm,
                         const char *source_uuid)
{
    xmlNodePtr root = xmlDocGetRootElement(storage->domain);
    if (domain_storage(storage, root, false, true) < 0 ||
        clone_identity(storage, root, name) < 0 ||
        rewrite_tpm(storage, root, tpm) < 0 ||
        mark_clone_backing(storage, root) < 0)
        return -1;

    for (int i = 0; i < storage->snapshot_count; i++) {
        xmlNodePtr snapshot = xmlDocGetRootElement(storage->snapshots[i].xml);
        if (!child(snapshot, "domain"))
            return fail(storage, "Snapshot lacks the saved VM configuration needed to clone it");
        if (snapshot_storage(storage, snapshot, true, true) < 0)
            return -1;
        if (inherit_snapshot_label(snapshot, source_uuid) < 0)
            return fail(storage, "Cannot link the cloned snapshot display name");
        for (size_t j = 0; j < sizeof(snapshot_domain_tags) / sizeof(snapshot_domain_tags[0]); j++) {
            xmlNodePtr domain = child(snapshot, snapshot_domain_tags[j]);
            if (domain && (clone_identity(storage, domain, name) < 0 ||
                           rewrite_tpm(storage, domain, tpm) < 0 ||
                           mark_clone_backing(storage, domain) < 0))
                return -1;
        }
    }
    return 0;
}

static int define_snapshots(storage_t *storage, virDomainPtr domain, const snapshot_t *snapshots)
{
    for (int i = 0; i < storage->snapshot_count; i++) {
        const snapshot_t *snapshot = &snapshots[i];
        xmlChar *xml = NULL;
        xmlDocDumpMemory(snapshot->xml, &xml, NULL);
        unsigned int flags = VIR_DOMAIN_SNAPSHOT_CREATE_REDEFINE;
        if (snapshot->current)
            flags |= VIR_DOMAIN_SNAPSHOT_CREATE_CURRENT;

        virDomainSnapshotPtr imported = xml
            ? virDomainSnapshotCreateXML(domain, (const char *)xml, flags) : NULL;
        xmlFree(xml);
        if (!imported)
            return libvirt_failed(storage, "Cannot define VM snapshot");
        virDomainSnapshotFree(imported);
    }
    return 0;
}

int lv_storage_clone(virDomainPtr domain, const char *name, vm_clone_tpm_t tpm,
                     const char *clone_root, char **directory, vm_clone_progress_fn progress,
                     char *error, size_t size)
{
    storage_t storage = {
        .connection = virDomainGetConnect(domain), .first_disk = SIZE_MAX,
        .progress = progress, .error = error, .error_size = size
    };
    virDomainPtr clone = NULL;
    char *source_directory = NULL;
    int source_fd = -1;
    bool directory_created = false;
    int rc = -1;
    if (!valid_name(name)) {
        fail(&storage, "Use 1–128 letters, digits, dots, underscores or hyphens for the clone name");
        goto done;
    }
    if (name_available(&storage, name) < 0 || load_storage(&storage, domain, true) < 0)
        goto done;

    storage.macs = json_object();
    if (!storage.macs || generate_uuid(storage.uuid) < 0) {
        fail(&storage, "Cannot create clone identity");
        goto done;
    }
    char source_uuid[VIR_UUID_STRING_BUFLEN];
    if (virDomainGetUUIDString(domain, source_uuid) < 0) {
        libvirt_failed(&storage, "Cannot read the source VM UUID");
        goto done;
    }
    const char *source_name = virDomainGetName(domain);
    struct stat directory_mode;
    source_directory = source_vm_directory(&storage, source_name);
    if (!source_directory || stat(source_directory, &directory_mode) < 0) {
        fail(&storage, "Cannot read the source VM directory permissions");
        goto done;
    }
    source_fd = open(source_directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (assign_destinations(&storage, source_name, source_directory, name, clone_root) < 0 ||
        (storage.mount_permissions && record_export_inventory(&storage, name) < 0) ||
        rewrite_clone(&storage, name, tpm, source_uuid) < 0)
        goto done;
    if (mkdir(storage.directory, 0700) < 0) {
        fail(&storage, "Cannot create %s: %s", storage.directory, strerror(errno));
        goto done;
    }
    directory_created = true;

    for (size_t i = 0; i < storage.count; i++)
        if (!storage.images[i].missing && copy_image(&storage, &storage.images[i]) < 0)
            goto done;
    if (progress)
        progress(VM_CLONE_FINALIZING, storage.bytes_written);
    for (size_t i = 0; i < storage.count; i++)
        if (relink_backing(&storage, &storage.images[i]) < 0)
            goto done;
    if (check_shut_off(&storage, domain) < 0 || name_available(&storage, name) < 0)
        goto done;
    for (size_t i = 0; i < storage.count; i++) {
        struct stat st;
        image_t *image = &storage.images[i];
        if (image->missing)
            continue;
        if (lstat(image->source, &st) < 0 || !unchanged(&image->stat, &st)) {
            fail(&storage, "Source storage changed during the clone: %s", image->source);
            goto done;
        }
    }
    xmlChar *xml = NULL;
    xmlDocDumpMemory(storage.domain, &xml, NULL);
    if (xml)
        clone = virDomainDefineXMLFlags(storage.connection, (const char *)xml,
                                        VIR_DOMAIN_DEFINE_VALIDATE);
    xmlFree(xml);
    if (!clone) {
        libvirt_failed(&storage, "Cannot define cloned VM");
        goto done;
    }
    rc = define_snapshots(&storage, clone, storage.snapshots);
    if (rc == 0)
        rc = export_clone(&storage, clone, source_name, source_fd, &directory_mode);
    if (rc == 0) {
        *directory = storage.directory;
        storage.directory = NULL;
    }

done:
    if (rc < 0 && directory_created) {
        if (clone && virDomainUndefineFlags(clone, undefine_flags(
                          xmlDocGetRootElement(storage.domain))) < 0) {
            fail(&storage, "Clone failed and could not be undone. Inspect %s in libvirt and %s.",
                 name, storage.directory);
        } else {
            int folder = open(storage.directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (folder < 0 || delete_clone_exports(folder, storage.directory, storage.uuid, NULL) < 0)
                log_msg(LOG_ERROR, "Cannot remove partial clone exports in %s", storage.directory);
            if (folder >= 0)
                close(folder);
            for (size_t i = 0; i < storage.count; i++)
                if (storage.images[i].created && unlink(storage.images[i].destination) < 0)
                    log_msg(LOG_ERROR, "Cannot remove partial clone file %s: %s",
                            storage.images[i].destination, strerror(errno));
            if (rmdir(storage.directory) < 0)
                fail(&storage, "Clone failed and cleanup was incomplete. Inspect %s.", storage.directory);
        }
    }
    if (clone)
        virDomainFree(clone);
    if (source_fd >= 0)
        close(source_fd);
    free(source_directory);
    free_storage(&storage);
    return rc;
}

static bool folder_contains(const char *folder, const char *path)
{
    size_t length = strlen(folder);
    return strncmp(path, folder, length) == 0 && (path[length] == '/' || path[length] == '\0');
}

static const char *path_in_folder(const char *folder, const char *path, char **resolved)
{
    *resolved = NULL;
    if (!path || path[0] != '/')
        return NULL;
    if (folder_contains(folder, path))
        return path;
    *resolved = realpath(path, NULL);
    return *resolved && folder_contains(folder, *resolved) ? *resolved : NULL;
}

static bool xml_uses_folder(xmlNodePtr node, const char *folder)
{
    for (; node; node = node->next) {
        char *resolved;
        if (node->type == XML_TEXT_NODE) {
            bool matches = path_in_folder(folder, (const char *)node->content, &resolved) != NULL;
            free(resolved);
            if (matches)
                return true;
        }
        if (node->type != XML_ELEMENT_NODE)
            continue;
        for (xmlAttrPtr attr = node->properties; attr; attr = attr->next) {
            xmlChar *value = xmlNodeListGetString(node->doc, attr->children, 1);
            bool matches = path_in_folder(folder, (const char *)value, &resolved) != NULL;
            free(resolved);
            xmlFree(value);
            if (matches)
                return true;
        }
        if (xml_uses_folder(node->children, folder))
            return true;
    }
    return false;
}

static int check_file_use(storage_t *storage, const struct stat *stat, const char *user)
{
    for (size_t i = 0; i < storage->count; i++) {
        image_t *image = &storage->images[i];
        if (image->owned && !image->missing && same_file(&image->stat, stat))
            return fail(storage, "Cannot %s %s. It is also used by %s.",
                        storage->rename_source ? "move" : "delete", image->source, user);
    }
    return 0;
}

static int check_reference(storage_t *storage, const char *path, const char *format,
                           const char *user)
{
    if (!path)
        return 0;
    if (path[0] != '/')
        return fail(storage, "Cannot verify the storage path of %s", user);

    struct stat statbuf;
    if (stat(path, &statbuf) < 0) {
        if (errno == ENOENT)
            return 0;
        return fail(storage, "Cannot verify %s storage at %s: %s", user, path, strerror(errno));
    }
    if (!S_ISREG(statbuf.st_mode))
        return 0;
    if (check_file_use(storage, &statbuf, user) < 0)
        return -1;
    if (str_eq(format, "raw"))
        return 0;
    if (!str_eq(format, "qcow2"))
        return fail(storage, "Cannot verify the disk format of %s at %s", user, path);

    char *canonical = realpath(path, NULL);
    storage_t chain = {.error = storage->error, .error_size = storage->error_size};
    size_t index;
    int rc = add_image(&chain, canonical, "qcow2", false, false, false, 0, &index);
    for (size_t i = 0; rc == 0 && i < chain.count; i++)
        rc = check_file_use(storage, &chain.images[i].stat, user);
    free_storage(&chain);
    free(canonical);
    return rc;
}

static int check_source_use(storage_t *storage, xmlNodePtr source, const char *format,
                            const char *user)
{
    xmlChar *file = xmlGetProp(source, BAD_CAST "file");
    int rc = 0;
    if (file) {
        rc = check_reference(storage, (const char *)file, format, user);
    } else if (xmlHasProp(source, BAD_CAST "pool")) {
        xmlChar *pool_name = xmlGetProp(source, BAD_CAST "pool");
        xmlChar *volume_name = xmlGetProp(source, BAD_CAST "volume");
        virStoragePoolPtr pool = pool_name
            ? virStoragePoolLookupByName(storage->connection, (const char *)pool_name) : NULL;
        virStorageVolPtr volume = pool && volume_name
            ? virStorageVolLookupByName(pool, (const char *)volume_name) : NULL;
        char *path = volume ? virStorageVolGetPath(volume) : NULL;
        rc = path ? check_reference(storage, path, format, user)
                  : fail(storage, "Cannot resolve the storage volume of %s", user);
        free(path);
        if (volume)
            virStorageVolFree(volume);
        if (pool)
            virStoragePoolFree(pool);
        xmlFree(volume_name);
        xmlFree(pool_name);
    }
    xmlFree(file);
    return rc;
}

static int check_disk_use(storage_t *storage, xmlNodePtr disk, const char *user)
{
    xmlNodePtr source = child(disk, "source");
    xmlNodePtr driver = child(disk, "driver");
    xmlChar *type = driver ? xmlGetProp(driver, BAD_CAST "type") : NULL;
    const char *format = type ? (const char *)type : NULL;
    if (!format && property_is(disk, "device", "cdrom"))
        format = "raw";
    int rc = source ? check_source_use(storage, source, format, user) : 0;
    xmlFree(type);
    for (xmlNodePtr store = child(disk, "backingStore"); rc == 0 && store;
         store = child(store, "backingStore")) {
        xmlNodePtr store_source = child(store, "source");
        xmlNodePtr store_format = child(store, "format");
        xmlChar *value = store_format ? xmlGetProp(store_format, BAD_CAST "type") : NULL;
        if (store_source)
            rc = check_source_use(storage, store_source, (const char *)value, user);
        xmlFree(value);
    }
    return rc;
}

static int check_domain_use(storage_t *storage, xmlNodePtr domain, const char *user, bool own)
{
    xmlNodePtr os = child(domain, "os");
    xmlNodePtr loader = child(os, "loader");
    if (loader) {
        xmlChar *path = xmlNodeGetContent(loader);
        int rc = path && *path ? check_reference(storage, (const char *)path, "raw", user) : 0;
        xmlFree(path);
        if (rc < 0)
            return -1;
    }
    xmlNodePtr nvram = child(os, "nvram");
    if (nvram && !own) {
        xmlNodePtr source = child(nvram, "source");
        xmlChar *path = source ? xmlGetProp(source, BAD_CAST "file") : xmlNodeGetContent(nvram);
        int rc = check_reference(storage, (const char *)path, "raw", user);
        xmlFree(path);
        if (rc < 0)
            return -1;
    }
    xmlNodePtr varstore = child(os, "varstore");
    if (varstore && !own) {
        xmlChar *path = xmlGetProp(varstore, BAD_CAST "path");
        int rc = check_reference(storage, (const char *)path, "raw", user);
        xmlFree(path);
        if (rc < 0)
            return -1;
    }

    xmlNodePtr devices = child(domain, "devices");
    for (xmlNodePtr disk = devices ? devices->children : NULL; disk; disk = disk->next) {
        if (!is_element(disk, "disk"))
            continue;
        if (own && property_is(disk, "device", "disk") && !child(disk, "readonly"))
            continue;
        if (check_disk_use(storage, disk, user) < 0)
            return -1;
    }
    return 0;
}

static int check_snapshot_use(storage_t *storage, xmlNodePtr snapshot, const char *user)
{
    xmlNodePtr memory = child(snapshot, "memory");
    if (property_is(memory, "snapshot", "external")) {
        xmlChar *path = xmlGetProp(memory, BAD_CAST "file");
        int rc = check_reference(storage, (const char *)path, "raw", user);
        xmlFree(path);
        if (rc < 0)
            return -1;
    }
    for (size_t i = 0; i < sizeof(snapshot_disk_tags) / sizeof(snapshot_disk_tags[0]); i++) {
        xmlNodePtr disks = child(snapshot, snapshot_disk_tags[i]);
        for (xmlNodePtr disk = disks ? disks->children : NULL; disk; disk = disk->next)
            if (is_element(disk, "disk") && check_disk_use(storage, disk, user) < 0)
                return -1;
    }
    for (size_t i = 0; i < sizeof(snapshot_domain_tags) / sizeof(snapshot_domain_tags[0]); i++)
        if (check_domain_use(storage, child(snapshot, snapshot_domain_tags[i]), user, false) < 0)
            return -1;
    return 0;
}

static int check_peer(storage_t *storage, virDomainPtr peer)
{
    const char *name = virDomainGetName(peer);
    int active = virDomainIsActive(peer);
    int persistent = virDomainIsPersistent(peer);
    if (active < 0 || persistent < 0)
        return fail(storage, "Cannot verify VM status for %s", name);

    for (int live = 0; live <= 1; live++) {
        if ((live && !active) || (!live && !persistent))
            continue;
        xmlDocPtr xml = parse_xml(virDomainGetXMLDesc(peer, live ? 0 : VIR_DOMAIN_XML_INACTIVE));
        if (!xml)
            return fail(storage, "Cannot verify storage for %s", name);
        xmlNodePtr root = xmlDocGetRootElement(xml);
        int rc = storage->rename_source && xml_uses_folder(root, storage->rename_source)
            ? fail(storage, "%s also uses files in the VM folder.", name)
            : check_domain_use(storage, root, name, false);
        xmlFreeDoc(xml);
        if (rc < 0)
            return -1;
    }

    virDomainSnapshotPtr *snapshots = NULL;
    int count = virDomainListAllSnapshots(peer, &snapshots, 0);
    if (count < 0)
        return fail(storage, "Cannot verify snapshots for %s", name);

    int rc = 0;
    for (int i = 0; i < count; i++) {
        if (rc == 0) {
            xmlDocPtr xml = parse_xml(virDomainSnapshotGetXMLDesc(snapshots[i], 0));
            xmlNodePtr root = xmlDocGetRootElement(xml);
            if (!root)
                rc = fail(storage, "Cannot verify snapshot storage for %s", name);
            else if (storage->rename_source && xml_uses_folder(root, storage->rename_source))
                rc = fail(storage, "%s has a snapshot that also uses files in the VM folder.", name);
            else
                rc = check_snapshot_use(storage, root, name);
            xmlFreeDoc(xml);
        }
        virDomainSnapshotFree(snapshots[i]);
    }
    free(snapshots);
    return rc;
}

static int check_shared_use(storage_t *storage, virDomainPtr domain)
{
    const char *readonly = "this VM's read-only or removable devices";
    if (check_domain_use(storage, xmlDocGetRootElement(storage->domain), readonly, true) < 0)
        return -1;
    for (int i = 0; i < storage->snapshot_count; i++) {
        xmlNodePtr snapshot = xmlDocGetRootElement(storage->snapshots[i].xml);
        for (size_t j = 0; j < sizeof(snapshot_domain_tags) / sizeof(snapshot_domain_tags[0]); j++)
            if (check_domain_use(storage, child(snapshot, snapshot_domain_tags[j]), readonly, true) < 0)
                return -1;
    }

    virDomainPtr *domains = NULL;
    int count = virConnectListAllDomains(storage->connection, &domains, 0);
    if (count < 0)
        return libvirt_failed(storage, "Cannot check for shared VM storage");

    int rc = 0;
    const char *name = virDomainGetName(domain);
    for (int i = 0; i < count; i++) {
        if (rc == 0 && !str_eq(virDomainGetName(domains[i]), name))
            rc = check_peer(storage, domains[i]);
        virDomainFree(domains[i]);
    }
    free(domains);
    return rc;
}

static bool can_remove(image_t *image)
{
    struct stat st;
    if (lstat(image->source, &st) < 0 || !unchanged(&image->stat, &st))
        return false;
    char *parent = parent_directory(image->source);
    bool accessible = parent && access(parent, W_OK | X_OK) == 0;
    free(parent);
    return accessible;
}

typedef struct {
    int directory;
    char *old_name;
    char *new_name;
    struct stat original;
    bool saved;
    bool installed;
} rename_export_t;

typedef struct {
    storage_t *storage;
    const char *old_name;
    const char *new_name;
    int folder;
    int snapshots;
    int stage;
    rename_export_t *exports;
    size_t count;
} rename_plan_t;

static const char *filename_of(const char *path)
{
    return strrchr(path, '/') + 1;
}

static int move_without_replace(int from, const char *old, int to, const char *new)
{
#if defined(__linux__)
    return renameat2(from, old, to, new, RENAME_NOREPLACE);
#elif defined(__APPLE__)
    return renameatx_np(from, old, to, new, RENAME_EXCL);
#else
    errno = ENOTSUP;
    return -1;
#endif
}

static bool path_absent(int directory, const char *name)
{
    struct stat st;
    return fstatat(directory, name, &st, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT;
}

static bool has_vm_export(int parent, const char *folder, const char *filename)
{
    int fd = openat(parent, folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool found = !path_absent(fd, filename);
    close(fd);
    return found;
}

static int plan_image_names(rename_plan_t *plan)
{
    storage_t *storage = plan->storage;
    size_t length = strlen(plan->old_name);
    for (size_t i = 0; i < storage->count; i++) {
        image_t *image = &storage->images[i];
        if (!folder_contains(storage->rename_source, image->source)) {
            if (image->firmware)
                continue; /* Libvirt-managed UEFI variables can stay at their existing path. */
            return fail(storage, "Place the VM's disks and backing files in its named folder before renaming.");
        }
        const char *filename = image->source + strlen(storage->rename_source) + 1;
        if (!*filename || strchr(filename, '/'))
            return fail(storage, "Place the VM's disk files directly inside its named folder before renaming.");
        const char *suffix = strncmp(filename, plan->old_name, length) == 0
            ? filename + length : NULL;
        bool named = suffix && (*suffix == '.' || *suffix == '-' || *suffix == '_');
        image->destination = named ? str_fmt("%s/%s%s", storage->directory, plan->new_name, suffix)
                                   : str_fmt("%s/%s", storage->directory, filename);
        if (!image->destination)
            return fail(storage, "Cannot allocate renamed disk paths");
        if (named && !path_absent(plan->folder, filename_of(image->destination)))
            return fail(storage, "A file named %s already exists in the VM folder", filename_of(image->destination));
        image->owned = true; /* Verify that all files in the moved chain are private. */
    }
    return 0;
}

static char *renamed_path(rename_plan_t *plan, const char *text)
{
    storage_t *storage = plan->storage;
    for (size_t i = 0; i < storage->count; i++) {
        image_t *image = &storage->images[i];
        if (image->destination && str_eq(text, image->source))
            return strdup(image->destination);
    }
    return str_fmt("%s%s", storage->directory, text + strlen(storage->rename_source));
}

static int rewrite_xml_paths(rename_plan_t *plan, xmlNodePtr node)
{
    const char *source = plan->storage->rename_source;
    for (; node; node = node->next) {
        char *resolved;
        if (node->type == XML_TEXT_NODE) {
            const char *value = path_in_folder(source, (const char *)node->content, &resolved);
            if (value) {
                char *path = renamed_path(plan, value);
                if (path)
                    xmlNodeSetContent(node, BAD_CAST path);
                free(resolved);
                if (!path)
                    return -1;
                free(path);
            } else {
                free(resolved);
            }
        }
        if (node->type != XML_ELEMENT_NODE)
            continue;
        for (xmlAttrPtr attr = node->properties; attr; attr = attr->next) {
            xmlChar *value = xmlNodeListGetString(node->doc, attr->children, 1);
            const char *match = path_in_folder(source, (const char *)value, &resolved);
            if (match) {
                char *path = renamed_path(plan, match);
                bool ok = path && xmlSetNsProp(node, attr->ns, attr->name, BAD_CAST path);
                free(path);
                if (!ok) {
                    free(resolved);
                    xmlFree(value);
                    return -1;
                }
            }
            free(resolved);
            xmlFree(value);
        }
        if (rewrite_xml_paths(plan, node->children) < 0)
            return -1;
    }
    return 0;
}

static int update_export_manifest(rename_plan_t *plan, json_t *manifest)
{
    char *name = str_fmt("%s.xml", plan->new_name);
    int rc = name ? json_object_set_new(manifest, "domain", json_string(name)) : -1;
    free(name);
    if (rc == 0 && json_object_get(manifest, "directory"))
        rc = json_object_set_new(manifest, "directory", json_string(plan->storage->directory));
    return rc;
}

static int rename_xml_domain(rename_plan_t *plan, xmlNodePtr domain)
{
    if (!node_text_is(domain, "uuid", plan->storage->uuid))
        return 0;
    xmlNodePtr name = child(domain, "name");
    if (name)
        xmlNodeSetContent(name, BAD_CAST plan->new_name);
    xmlNodePtr marker = clone_metadata(domain);
    for (xmlNodePtr node = marker ? marker->children : NULL; node; node = node->next) {
        if (node->type != XML_ELEMENT_NODE || node->ns != marker->ns)
            continue;
        xmlChar *value = xmlNodeGetContent(node);
        if (xmlStrEqual(node->name, BAD_CAST "exports")) {
            json_t *manifest = value ? json_loads((const char *)value, JSON_REJECT_DUPLICATES, NULL) : NULL;
            char *json = update_export_manifest(plan, manifest) == 0 ? json_dumps(manifest, JSON_COMPACT) : NULL;
            json_decref(manifest);
            if (!json) {
                xmlFree(value);
                return -1;
            }
            /* JSON can contain literal ampersands in storage paths. */
            xmlNodeSetContent(node, NULL);
            xmlNodePtr text = xmlNewText(BAD_CAST json);
            free(json);
            if (!text || !xmlAddChild(node, text)) {
                xmlFree(value);
                return -1;
            }
        } else if (xmlStrEqual(node->name, BAD_CAST "file")) {
            for (size_t i = 0; i < plan->storage->count; i++) {
                image_t *image = &plan->storage->images[i];
                if (image->destination && str_eq((const char *)value, filename_of(image->source))) {
                    xmlNodeSetContent(node, NULL);
                    xmlNodePtr text = xmlNewText(BAD_CAST filename_of(image->destination));
                    if (!text || !xmlAddChild(node, text)) {
                        xmlFree(value);
                        return -1;
                    }
                    break;
                }
            }
        }
        xmlFree(value);
    }
    return 0;
}

static int rewrite_rename_xml(rename_plan_t *plan, xmlDocPtr xml)
{
    xmlNodePtr root = xmlDocGetRootElement(xml);
    if (is_element(root, "domain") && rename_xml_domain(plan, root) < 0)
        return -1;
    if (is_element(root, "domainsnapshot"))
        for (size_t i = 0; i < sizeof(snapshot_domain_tags) / sizeof(snapshot_domain_tags[0]); i++)
            if (rename_xml_domain(plan, child(root, snapshot_domain_tags[i])) < 0)
                return -1;
    return rewrite_xml_paths(plan, root);
}

/* Stage replacement exports first. Keep their original files until the VM
 * definition, snapshots and disk paths have all been updated. */
static int stage_rename_export(rename_plan_t *plan, int directory, const char *old,
                               const char *new, const struct stat *st, const char *contents)
{
    if (!contents || (!str_eq(old, new) && !path_absent(directory, new)))
        return fail(plan->storage, "Cannot replace the VM export %s", new);
    rename_export_t *exports = realloc(plan->exports, (plan->count + 1) * sizeof(*exports));
    if (!exports)
        return fail(plan->storage, "Cannot allocate rename exports");
    plan->exports = exports;
    rename_export_t *entry = &exports[plan->count];
    *entry = (rename_export_t){.directory = directory, .old_name = strdup(old), .new_name = strdup(new),
                               .original = *st};
    char staged[32];
    snprintf(staged, sizeof(staged), "new-%zu", plan->count++);
    if (!entry->old_name || !entry->new_name)
        return fail(plan->storage, "Cannot allocate an export filename");
    return write_export(plan->storage, plan->stage, staged, contents, st);
}

static int stage_rename_xml(rename_plan_t *plan, int dir, const char *old, const char *new, bool domain)
{
    struct stat st;
    xmlDocPtr doc = read_export_xml(dir, old, &st);
    xmlNodePtr root = xmlDocGetRootElement(doc);
    bool matches = domain ? is_element(root, "domain") && node_text_is(root, "name", plan->old_name) &&
                            node_text_is(root, "uuid", plan->storage->uuid)
                          : is_element(root, "domainsnapshot") &&
                            node_text_is(child(root, "domain"), "uuid", plan->storage->uuid);
    int rc = 0;
    if (matches) {
        xmlChar *text = NULL;
        if (rewrite_rename_xml(plan, doc) == 0)
            xmlDocDumpMemory(doc, &text, NULL);
        rc = stage_rename_export(plan, dir, old, new, &st, (const char *)text);
        xmlFree(text);
    } else if (domain && !path_absent(dir, old)) {
        rc = fail(plan->storage, "%s does not match this VM", old);
    }
    xmlFreeDoc(doc);
    return rc;
}

static int stage_rename_exports(rename_plan_t *plan, const char *old_xml, const char *new_xml)
{
    if (stage_rename_xml(plan, plan->folder, old_xml, new_xml, true) < 0)
        return -1;

    plan->snapshots = openat(plan->folder, "snapshots", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (plan->snapshots < 0)
        return errno == ENOENT ? 0 : fail(plan->storage, "Cannot open the VM's snapshot exports");
    int scan = dup(plan->snapshots);
    DIR *dir = scan < 0 ? NULL : fdopendir(scan);
    if (!dir) {
        if (scan >= 0)
            close(scan);
        return fail(plan->storage, "Cannot list the VM's snapshot exports");
    }

    int rc = 0;
    while (rc == 0) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno)
                rc = fail(plan->storage, "Cannot read the VM's snapshot exports");
            break;
        }
        if (xml_export_name(entry->d_name))
            rc = stage_rename_xml(plan, plan->snapshots, entry->d_name, entry->d_name, false);
    }
    closedir(dir);

    struct stat st;
    int fd = open_regular_export(plan->snapshots, EXPORT_MANIFEST, &st);
    if (rc == 0 && fd >= 0) {
        json_t *manifest = json_loadfd(fd, JSON_REJECT_DUPLICATES, NULL);
        if (str_eq(json_string_value(json_object_get(manifest, "uuid")), plan->storage->uuid) &&
            str_eq(json_string_value(json_object_get(manifest, "domain")), old_xml)) {
            char *json = update_export_manifest(plan, manifest) == 0 ? json_dumps(manifest, JSON_COMPACT) : NULL;
            rc = stage_rename_export(plan, plan->snapshots, EXPORT_MANIFEST, EXPORT_MANIFEST, &st, json);
            free(json);
        }
        json_decref(manifest);
    }
    if (fd >= 0)
        close(fd);
    return rc;
}

static int install_rename_exports(rename_plan_t *plan)
{
    for (size_t i = 0; i < plan->count; i++) {
        rename_export_t *entry = &plan->exports[i];
        char original[32], staged[32];
        snprintf(original, sizeof(original), "old-%zu", i);
        snprintf(staged, sizeof(staged), "new-%zu", i);
        struct stat st;
        if (fstatat(entry->directory, entry->old_name, &st, AT_SYMLINK_NOFOLLOW) < 0 ||
            !unchanged(&entry->original, &st))
            return fail(plan->storage, "Export changed while preparing the rename: %s", entry->old_name);
        if (move_without_replace(entry->directory, entry->old_name, plan->stage, original) < 0)
            return fail(plan->storage, "Cannot set aside %s: %s", entry->old_name, strerror(errno));
        entry->saved = true;
        if (move_without_replace(plan->stage, staged, entry->directory, entry->new_name) < 0)
            return fail(plan->storage, "Cannot install %s: %s", entry->new_name, strerror(errno));
        entry->installed = true;
    }
    return 0;
}

static bool restore_rename_exports(rename_plan_t *plan)
{
    bool ok = true;
    for (size_t i = plan->count; i > 0; i--) {
        rename_export_t *entry = &plan->exports[i - 1];
        char original[32];
        snprintf(original, sizeof(original), "old-%zu", i - 1);
        if (entry->installed && unlinkat(entry->directory, entry->new_name, 0) < 0)
            ok = false;
        if (entry->saved && move_without_replace(plan->stage, original, entry->directory, entry->old_name) < 0)
            ok = false;
    }
    return ok;
}

static virDomainPtr define_rename_config(storage_t *storage, xmlDocPtr xml)
{
    xmlChar *data = NULL;
    xmlDocDumpMemory(xml, &data, NULL);
    virDomainPtr result = data ? virDomainDefineXMLFlags(storage->connection, (const char *)data,
                                                        VIR_DOMAIN_DEFINE_VALIDATE) : NULL;
    xmlFree(data);
    return result;
}

static int clear_snapshot_metadata(storage_t *storage, virDomainPtr domain)
{
    virDomainSnapshotPtr *snapshots = NULL;
    int count = virDomainListAllSnapshots(domain, &snapshots, VIR_DOMAIN_SNAPSHOT_LIST_TOPOLOGICAL);
    if (count < 0)
        return libvirt_failed(storage, "Cannot list snapshot metadata for rename");
    int rc = 0;
    for (int i = count - 1; i >= 0; i--) {
        if (rc == 0 && virDomainSnapshotDelete(snapshots[i], VIR_DOMAIN_SNAPSHOT_DELETE_METADATA_ONLY) < 0)
            rc = libvirt_failed(storage, "Cannot replace snapshot metadata for rename");
        virDomainSnapshotFree(snapshots[i]);
    }
    free(snapshots);
    return rc;
}

static int save_rename_definition(rename_plan_t *plan, const char *name, xmlDocPtr xml)
{
    const struct stat mode = {.st_mode = 0600, .st_uid = geteuid(), .st_gid = getegid()};
    xmlChar *text = NULL;
    xmlDocDumpMemory(xml, &text, NULL);
    int rc = text ? write_export(plan->storage, plan->stage, name, (const char *)text, &mode)
                  : fail(plan->storage, "Cannot save recovery XML for rename");
    xmlFree(text);
    return rc;
}

int lv_storage_rename(virDomainPtr domain, const char *new_name, const char *const *locations,
                      size_t location_count, char *error, size_t size)
{
    storage_t storage = {.connection = virDomainGetConnect(domain), .first_disk = SIZE_MAX,
                         .error = error, .error_size = size};
    char *old_name = strdup(virDomainGetName(domain));
    rename_plan_t plan = {.storage = &storage, .old_name = old_name, .new_name = new_name,
                          .folder = -1, .snapshots = -1, .stage = -1};
    char *parent = NULL, *source = NULL, *staging = NULL, *old_xml = NULL, *new_xml = NULL;
    int parent_fd = -1, rc = -1;
    bool renamed = false, moved = false, changed_config = false, undo_ok = true, stage_created = false;
    virDomainPtr renamed_domain = NULL;
    xmlDocPtr updated = NULL;
    snapshot_t *snapshots = NULL;

    if (!old_name || !valid_name(new_name) || str_eq(old_name, new_name)) {
        fail(&storage, "Enter a different name with 1–128 letters, digits, dots, underscores or hyphens.");
        goto done;
    }
    if (name_available(&storage, new_name) < 0 || load_storage(&storage, domain, false) < 0)
        goto done;
    if (virDomainHasManagedSaveImage(domain, 0) != 0 || virDomainListAllCheckpoints(domain, NULL, 0) != 0) {
        fail(&storage, "Remove the VM's managed save or backup checkpoints before renaming.");
        goto done;
    }
    if (virDomainGetUUIDString(domain, storage.uuid) < 0 || storage.first_disk == SIZE_MAX) {
        fail(&storage, "Renaming requires a VM with a writable disk in its named folder.");
        goto done;
    }
    source = parent_directory(storage.images[storage.first_disk].source);
    storage.rename_source = source;
    if (!source || !str_eq(filename_of(source), old_name)) {
        fail(&storage, "Place the VM's disks in a dedicated folder named %s before renaming.", old_name);
        goto done;
    }
    parent = parent_directory(source);
    storage.directory = parent ? str_fmt("%s%s%s", parent, str_eq(parent, "/") ? "" : "/", new_name) : NULL;
    parent_fd = parent ? open(parent, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
    plan.folder = parent_fd < 0 ? -1 :
        openat(parent_fd, old_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (!storage.directory || plan.folder < 0 || !path_absent(parent_fd, new_name)) {
        fail(&storage, "Cannot open the VM folder or the destination %s already exists.", new_name);
        goto done;
    }
    old_xml = str_fmt("%s.xml", old_name);
    new_xml = str_fmt("%s.xml", new_name);
    if (!old_xml || !new_xml) {
        fail(&storage, "Cannot allocate VM export filenames");
        goto done;
    }
    for (size_t i = 0; i < location_count; i++) {
        char *root = *locations[i] ? realpath(locations[i], NULL) : NULL;
        if (!root)
            continue;
        if (!str_eq(root, parent)) {
            int fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (fd >= 0 && (has_vm_export(fd, old_name, old_xml) || has_vm_export(fd, new_name, new_xml))) {
                fail(&storage, "A VM export with the current or requested name exists in %s. Consolidate its exports first.", root);
                close(fd);
                free(root);
                goto done;
            }
            if (fd >= 0)
                close(fd);
        }
        free(root);
    }
#ifdef __linux__
    struct statfs fs;
    storage.mount_permissions = fstatfs(plan.folder, &fs) == 0 && fs.f_type == EXFAT_SUPER_MAGIC;
#endif
    if (plan_image_names(&plan) < 0 || check_shared_use(&storage, domain) < 0)
        goto done;

    updated = xmlCopyDoc(storage.domain, 1);
    snapshots = calloc((size_t)storage.snapshot_count, sizeof(*snapshots));
    if (!updated || rewrite_rename_xml(&plan, updated) < 0 || (storage.snapshot_count && !snapshots)) {
        fail(&storage, "Cannot prepare the renamed VM definition.");
        goto done;
    }
    for (int i = 0; i < storage.snapshot_count; i++) {
        xmlNodePtr original = xmlDocGetRootElement(storage.snapshots[i].xml);
        if (property_is(child(original, "memory"), "snapshot", "external")) {
            fail(&storage, "Renaming snapshots with separate RAM save files is unsupported.");
            goto done;
        }
        snapshots[i] = (snapshot_t){.xml = xmlCopyDoc(storage.snapshots[i].xml, 1),
                                     .current = storage.snapshots[i].current};
        if (!snapshots[i].xml || rewrite_rename_xml(&plan, snapshots[i].xml) < 0) {
            fail(&storage, "Cannot prepare the renamed VM's snapshot metadata.");
            goto done;
        }
    }

    staging = str_fmt("%s/.qswm-rename-XXXXXX", parent);
    if (!staging || !mkdtemp(staging)) {
        fail(&storage, "Cannot stage the VM rename in %s: %s", parent, strerror(errno));
        goto done;
    }
    stage_created = true;
    plan.stage = open(staging, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (plan.stage < 0) {
        fail(&storage, "Cannot open the rename staging directory");
        goto done;
    }
    if (save_rename_definition(&plan, "domain.xml", storage.domain) < 0)
        goto done;
    for (int i = 0; i < storage.snapshot_count; i++) {
        char name[32];
        snprintf(name, sizeof(name), "snapshot-%d.xml", i);
        if (save_rename_definition(&plan, name, storage.snapshots[i].xml) < 0)
            goto done;
    }
    if (stage_rename_exports(&plan, old_xml, new_xml) < 0 || check_shut_off(&storage, domain) < 0)
        goto done;

    for (size_t i = 0; i < storage.count; i++) {
        image_t *image = &storage.images[i];
        struct stat st;
        if (!image->missing && (lstat(image->source, &st) < 0 || !unchanged(&image->stat, &st))) {
            fail(&storage, "Storage changed while preparing the rename: %s", image->source);
            goto done;
        }
    }

    if (virDomainRename(domain, new_name, 0) < 0) {
        libvirt_failed(&storage, "Cannot rename the VM in libvirt");
        goto done;
    }
    renamed = true;
    if (move_without_replace(parent_fd, old_name, parent_fd, new_name) < 0) {
        fail(&storage, "Cannot rename the VM folder: %s", strerror(errno));
        goto done;
    }
    moved = true;
    for (size_t i = 0; i < storage.count; i++) {
        image_t *image = &storage.images[i];
        if (!image->destination || image->missing ||
            str_eq(filename_of(image->source), filename_of(image->destination)))
            continue;
        if (move_without_replace(plan.folder, filename_of(image->source), plan.folder,
                                 filename_of(image->destination)) < 0) {
            fail(&storage, "Cannot rename %s: %s", image->source, strerror(errno));
            goto done;
        }
        image->created = true;
    }
    for (size_t i = 0; i < storage.count; i++) {
        image_t *image = &storage.images[i];
        if (image->backing == SIZE_MAX || !image->destination)
            continue;
        image_t *base = &storage.images[image->backing];
        const char *relative = filename_of(base->destination);
        if (str_eq(image->backing_file, relative))
            continue;
        image->rebased = true;
        if (set_backing_file(image->destination, base->format, relative) < 0) {
            fail(&storage, "Cannot update the backing filename for %s", image->destination);
            goto done;
        }
    }
    changed_config = true;
    renamed_domain = define_rename_config(&storage, updated);
    if (!renamed_domain) {
        libvirt_failed(&storage, "Cannot update the renamed VM definition");
        goto done;
    }
    /* Existing snapshot definitions still contain the old domain name.
     * Libvirt accepts the rewritten definitions after removing their metadata. */
    if (clear_snapshot_metadata(&storage, renamed_domain) < 0 ||
        define_snapshots(&storage, renamed_domain, snapshots) < 0 || install_rename_exports(&plan) < 0)
        goto done;
    rc = 0;

done:
    if (rc < 0 && renamed) {
        undo_ok = restore_rename_exports(&plan);
        for (size_t i = 0; i < storage.count; i++) {
            image_t *image = &storage.images[i];
            if (image->rebased && set_backing_file(image->destination, storage.images[image->backing].format,
                                                   image->backing_file) < 0)
                undo_ok = false;
        }
        for (size_t i = 0; i < storage.count; i++) {
            image_t *image = &storage.images[i];
            if (image->created && move_without_replace(plan.folder, filename_of(image->destination),
                                                       plan.folder, filename_of(image->source)) < 0)
                undo_ok = false;
        }
        if (moved && move_without_replace(parent_fd, new_name, parent_fd, old_name) < 0)
            undo_ok = false;
        if (virDomainRename(renamed_domain ? renamed_domain : domain, old_name, 0) < 0) {
            undo_ok = false;
        } else if (changed_config) {
            virDomainPtr restored = define_rename_config(&storage, storage.domain);
            if (!restored || clear_snapshot_metadata(&storage, restored) < 0 ||
                define_snapshots(&storage, restored, storage.snapshots) < 0)
                undo_ok = false;
            if (restored)
                virDomainFree(restored);
        }
        if (!undo_ok) {
            log_msg(LOG_ERROR, "VM rename rollback failed for %s, UUID %s. Recovery exports: %s",
                    old_name, storage.uuid, staging);
            fail(&storage, "Rename did not finish and rollback was incomplete. Inspect %s and %s.", source, staging);
        }
    }
    for (size_t i = 0; i < plan.count; i++) {
        if (undo_ok) {
            char name[32];
            snprintf(name, sizeof(name), "old-%zu", i);
            unlinkat(plan.stage, name, 0);
            snprintf(name, sizeof(name), "new-%zu", i);
            unlinkat(plan.stage, name, 0);
        }
        free(plan.exports[i].old_name);
        free(plan.exports[i].new_name);
    }
    if (plan.stage >= 0 && undo_ok) {
        unlinkat(plan.stage, "domain.xml", 0);
        for (int i = 0; i < storage.snapshot_count; i++) {
            char name[32];
            snprintf(name, sizeof(name), "snapshot-%d.xml", i);
            unlinkat(plan.stage, name, 0);
        }
    }
    if (plan.stage >= 0)
        close(plan.stage);
    if (stage_created && undo_ok && rmdir(staging) < 0)
        log_msg(LOG_WARN, "Cannot remove rename staging directory %s: %s", staging, strerror(errno));
    if (plan.snapshots >= 0)
        close(plan.snapshots);
    if (plan.folder >= 0)
        close(plan.folder);
    if (parent_fd >= 0)
        close(parent_fd);
    if (renamed_domain)
        virDomainFree(renamed_domain);
    if (snapshots)
        for (int i = 0; i < storage.snapshot_count; i++)
            xmlFreeDoc(snapshots[i].xml);
    xmlFreeDoc(updated);
    free(snapshots);
    free(plan.exports);
    free(old_xml);
    free(new_xml);
    free(staging);
    free(source);
    free(parent);
    free(old_name);
    free_storage(&storage);
    return rc;
}

int lv_storage_delete(virDomainPtr domain, const char *const *locations,
                      size_t location_count, char *error, size_t size)
{
    storage_t storage = {
        .connection = virDomainGetConnect(domain), .first_disk = SIZE_MAX,
        .error = error, .error_size = size
    };
    int rc = -1;
    if (load_storage(&storage, domain, false) < 0)
        goto done;
    if (virDomainGetUUIDString(domain, storage.uuid) < 0) {
        libvirt_failed(&storage, "Cannot read the VM UUID");
        goto done;
    }
    load_clone_backing(&storage);
    if (check_shared_use(&storage, domain) < 0)
        goto done;

    for (size_t i = 0; i < storage.count; i++) {
        if (storage.images[i].owned && !storage.images[i].missing && !can_remove(&storage.images[i])) {
            fail(&storage, "Cannot safely remove %s. Check storage permissions and state.",
                 storage.images[i].source);
            goto done;
        }
    }
    if (check_shut_off(&storage, domain) < 0)
        goto done;

    xmlNodePtr root = xmlDocGetRootElement(storage.domain);
    if (virDomainUndefineFlags(domain, undefine_flags(root)) < 0) {
        libvirt_failed(&storage, "Cannot undefine VM");
        goto done;
    }

    /* A different libvirt client can start a domain between the state
     * check and undefine. An active domain then becomes transient. */
    virDomainPtr remaining = virDomainLookupByName(storage.connection, virDomainGetName(domain));
    if (remaining) {
        virDomainFree(remaining);
        fail(&storage, "The VM still exists after undefining it. Its disk files were kept.");
        goto done;
    }
    const virError *last_error = virGetLastError();
    if (!last_error || last_error->code != VIR_ERR_NO_DOMAIN) {
        libvirt_failed(&storage, "Cannot confirm that the VM was undefined. Its disk files were kept");
        goto done;
    }
    virResetLastError();

    rc = 0;
    for (size_t i = 0; i < storage.count; i++) {
        image_t *image = &storage.images[i];
        if (!image->owned || image->missing)
            continue;
        if (!can_remove(image) || unlink(image->source) < 0) {
            log_msg(LOG_ERROR, "VM was undefined but its file could not be removed: %s", image->source);
            if (rc == 0)
                rc = fail(&storage, "The VM was undefined. Some storage could not be removed, starting with %s.",
                          image->source);
        }
    }
    const char *name = virDomainGetName(domain);
    if (rc == 0 && !strchr(name, '/') && !str_eq(name, ".") && !str_eq(name, "..")) {
        xmlNodePtr marker = clone_metadata(root);
        if (storage.first_disk != SIZE_MAX) {
            char *disk_directory = parent_directory(storage.images[storage.first_disk].source);
            char *vm_directory = source_vm_directory(&storage, name);
            xmlChar *inventory = NULL;
            for (xmlNodePtr node = marker ? xmlFirstElementChild(marker) : NULL;
                 node; node = xmlNextElementSibling(node)) {
                if (node->ns == marker->ns && xmlStrEqual(node->name, BAD_CAST "exports")) {
                    inventory = xmlNodeGetContent(node);
                    break;
                }
            }
            if (!disk_directory || !vm_directory)
                rc = fail(&storage, "The VM was deleted. Cannot determine its export directory.");
            else if (cleanup_vm_directory(disk_directory, name, storage.uuid, true, marker != NULL,
                                          (const char *)inventory) < 0)
                rc = fail(&storage, "The VM was deleted. Some exports or folders remain in %s.", disk_directory);
            if (vm_directory && !str_eq(vm_directory, disk_directory) &&
                cleanup_vm_directory(vm_directory, name, storage.uuid, true, false, NULL) < 0 && rc == 0)
                rc = fail(&storage, "The VM was deleted. Some exports or folders remain in %s.", vm_directory);
            xmlFree(inventory);
            free(disk_directory);
            free(vm_directory);
        }
        for (size_t i = 0; i < location_count; i++) {
            if (!*locations[i])
                continue;
            char *directory = str_fmt("%s/%s", locations[i], name);
            if ((!directory || cleanup_vm_directory(directory, name, storage.uuid, false, false, NULL) < 0) && rc == 0)
                rc = fail(&storage, "The VM was deleted. Some exports or folders remain under %s.", locations[i]);
            free(directory);
        }
    }
done:
    free_storage(&storage);
    return rc;
}
