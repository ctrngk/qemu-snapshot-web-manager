#ifndef LIBVIRT_BACKEND_H
#define LIBVIRT_BACKEND_H

#include "vm_backend.h"

/* Get the libvirt backend vtable. */
vm_backend_t *libvirt_backend_get(void);

/* Set before serving requests. The path must remain valid for the server lifetime. */
void libvirt_backend_set_clone_root(const char *path);

/* Get the last libvirt error message (thread-local). */
const char *lv_get_last_error(void);

/* Convert NVRAM from raw to qcow2 format (required for internal snapshots
 * on UEFI VMs). VM must be shut off. Returns 0=converted, 1=already qcow2, -1=error. */
int lv_convert_nvram(const char *vm_name);

/* Check if a VM's NVRAM is in qcow2 format.
 * Returns: 1=qcow2, 0=not qcow2 (raw), -1=no NVRAM (not UEFI). */
int lv_check_nvram_format(const char *vm_name);

/* Enable shared memory (memoryBacking) on a VM for VirtioFS support.
 * Returns 0=enabled, -1=error. Idempotent if already enabled. */
int lv_enable_shared_memory(const char *vm_name);

/* Edit snapshot display name and description using libvirt REDEFINE.
 * Passing NULL for a field preserves its value.
 * Returns 0=success, -1=error. */
int lv_edit_snapshot_metadata(const char *vm_name, const char *snap_id,
                              const char *new_name, const char *new_description);

/* Scan for orphan snapshots in qcow2 files (metadata deleted but data remains).
 * Only works when VM is shut off. Returns count of orphans, fills arrays.
 * Caller must free each name and the array. Returns 0 if VM is running. */
int lv_scan_orphan_snapshots(const char *vm_name,
                              char ***orphan_names_out, int *orphan_count_out);

/* Delete all orphan snapshots from qcow2 files.
 * Returns number of orphans cleaned, or -1 on error. */
int lv_cleanup_orphan_snapshots(const char *vm_name);

#endif
