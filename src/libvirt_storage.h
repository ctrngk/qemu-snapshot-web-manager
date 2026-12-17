#ifndef QSWM_LIBVIRT_STORAGE_H
#define QSWM_LIBVIRT_STORAGE_H

#include <libvirt/libvirt.h>
#include <libxml/tree.h>
#include <stddef.h>
#include "vm_backend.h"

/* The caller holds an operation-local domain reference. Both operations
 * require a persistent, shut-off VM on a local QEMU connection. */
int lv_storage_has_tpm(virDomainPtr domain, char *error, size_t size);
int lv_storage_clone(virDomainPtr domain, const char *name, vm_clone_tpm_t tpm,
                     const char *clone_root, char **directory, vm_clone_progress_fn progress,
                     char *error, size_t size);
int lv_storage_delete(virDomainPtr domain, const char *const *locations,
                      size_t location_count, char *error, size_t size);
int lv_storage_rename(virDomainPtr domain, const char *new_name, const char *const *locations,
                      size_t location_count, char *error, size_t size);

json_t *lv_qcow2_info(const char *path, int allow_in_use);
int lv_qcow2_delete_snapshot(const char *path, const char *name);

json_t *lv_snapshot_labels_read(const char *description);
char *lv_snapshot_labels_format(const char *name, const char *description,
                               const char *origin);
int lv_snapshot_set_description(xmlNodePtr snapshot, const char *description);

#endif
