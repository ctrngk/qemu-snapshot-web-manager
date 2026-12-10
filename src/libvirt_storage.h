#ifndef QSWM_LIBVIRT_STORAGE_H
#define QSWM_LIBVIRT_STORAGE_H

#include <libvirt/libvirt.h>
#include <stddef.h>
#include "vm_backend.h"

/* The caller holds an operation-local domain reference. Both operations
 * require a persistent, shut-off VM on a local QEMU connection. */
int lv_storage_has_tpm(virDomainPtr domain, char *error, size_t size);
int lv_storage_clone(virDomainPtr domain, const char *name, vm_clone_tpm_t tpm,
                     char *error, size_t size);
int lv_storage_delete(virDomainPtr domain, char *error, size_t size);

json_t *lv_qcow2_info(const char *path, int allow_in_use);
int lv_qcow2_delete_snapshot(const char *path, const char *name);

#endif
