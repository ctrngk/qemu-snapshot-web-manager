#ifndef VM_BACKEND_H
#define VM_BACKEND_H

#include <stddef.h>
#include <stdint.h>
#include "snapshot.h"

/* ─── VM state enum ─── */
typedef enum {
    VM_RUNNING,
    VM_PAUSED,
    VM_SHUTOFF,
    VM_OTHER
} vm_state_t;

/* ─── VM info (returned by list_vms) ─── */
typedef struct {
    char *name;
    char *uuid;
    vm_state_t state;
    int vcpus;
    unsigned long memory_kb;
} vm_info_t;

/* ─── Shared folder info ─── */
typedef struct {
    char *source_dir;     /* host path */
    char *mount_tag;      /* guest mount tag */
    char *fs_type;        /* "virtiofs" or "9p" */
    int read_only;
    int mounted;          /* 1 if currently mounted in guest, 0 otherwise, -1 unknown */
    int needs_restart;    /* 1 if folder is in config but not in live VM */
} shared_folder_t;

/* ─── Guest OS types (detected via guest agent) ─── */
typedef enum {
    GUEST_OS_LINUX_SYSTEMD,
    GUEST_OS_LINUX_OPENRC,
    GUEST_OS_LINUX_OTHER,
    GUEST_OS_WINDOWS,
    GUEST_OS_FREEBSD,
    GUEST_OS_MACOS,
    GUEST_OS_UNKNOWN
} guest_os_t;

typedef enum {
    VM_CLONE_TPM_UNSPECIFIED,
    VM_CLONE_TPM_NEW,
    VM_CLONE_TPM_NONE
} vm_clone_tpm_t;

typedef enum {
    VM_CLONE_PREPARING,
    VM_CLONE_COPYING,
    VM_CLONE_SYNCING,
    VM_CLONE_FINALIZING
} vm_clone_phase_t;

typedef void (*vm_clone_progress_fn)(vm_clone_phase_t phase, uint64_t bytes_written);

typedef enum { VM_STORAGE_CLONE, VM_STORAGE_DELETE, VM_STORAGE_RENAME } vm_storage_action_t;

/* ─── Backend vtable ─── */
typedef struct vm_backend {
    const char *name;   /* "libvirt" or "utm" */

    /* Connection lifecycle */
    int  (*connect)(const char *uri);
    void (*disconnect)(void);

    /* VM listing */
    int  (*list_vms)(vm_info_t ***vms, int *count);
    void (*free_vm_list)(vm_info_t **vms, int count);

    /* VM lifecycle */
    int  (*vm_start)(const char *vm_name);
    int  (*vm_stop)(const char *vm_name);       /* graceful shutdown */
    int  (*vm_force_stop)(const char *vm_name); /* immediate power off */
    int  (*vm_pause)(const char *vm_name);
    int  (*vm_resume)(const char *vm_name);
    int  (*vm_clone_has_tpm)(const char *vm_name, const char *uuid);
    /* On success, the caller owns the returned directory path. */
    int  (*vm_clone)(const char *vm_name, const char *uuid, const char *new_name,
                     vm_clone_tpm_t tpm, const char *location, char **directory,
                     vm_clone_progress_fn progress);
    int  (*vm_delete)(const char *vm_name, const char *uuid,
                      const char *const *locations, size_t location_count);
    int  (*vm_rename)(const char *vm_name, const char *uuid, const char *new_name,
                      const char *const *locations, size_t location_count);

    /* Snapshot operations */
    int  (*list_snapshots)(const char *vm_name, snapshot_node_t **tree);
    int  (*create_snapshot)(const char *vm_name, const char *snap_name,
                            const char *description, snap_type_t type);
    int  (*delete_snapshot)(const char *vm_name, const char *snap_name,
                            int auto_merge);
    int  (*revert_snapshot)(const char *vm_name, const char *snap_name);
    int  (*merge_snapshot)(const char *vm_name, const char *snap_name);

    /* Shared folders */
    int  (*list_shared_folders)(const char *vm_name,
                                shared_folder_t **folders, int *count);
    void (*free_shared_folders)(shared_folder_t *folders, int count);

    /* Shared folder management */
    int  (*add_shared_folder)(const char *vm_name, const char *source_dir,
                              const char *mount_tag, int read_only,
                              const char *fs_type);  /* "virtiofs" or "9p" */
    int  (*remove_shared_folder)(const char *vm_name, const char *mount_tag);

    /* Mount/unmount shared folder inside guest via guest agent */
    int  (*mount_shared_folder)(const char *vm_name, const char *mount_tag,
                                 const char *fs_type);
    int  (*unmount_shared_folder)(const char *vm_name, const char *mount_tag);

    /* Check mount status inside guest via guest agent */
    int  (*check_mount_status)(const char *vm_name,
                                shared_folder_t *folders, int count);

    /* Auto-mount: check if auto-mount timer is installed in guest */
    int  (*check_automount_status)(const char *vm_name);  /* returns 1=active, 0=inactive, -1=error */

    /* Auto-mount: install auto-mount systemd service in guest */
    int  (*setup_automount)(const char *vm_name, char **out_msg);

    /* Guest OS detection via guest agent */
    guest_os_t (*detect_guest_os)(const char *vm_name);
} vm_backend_t;

/* ─── Backend registry ─── */

/* Get the currently active backend. Returns NULL if none set. */
vm_backend_t *backend_get(void);

/* Set the active backend. Called at startup. */
void backend_set(vm_backend_t *be);

/* Helper: convert vm_state_t to display string */
static inline const char *vm_state_str(vm_state_t s) {
    switch (s) {
    case VM_RUNNING: return "running";
    case VM_PAUSED:  return "paused";
    case VM_SHUTOFF: return "shut off";
    case VM_OTHER:   return "other";
    default:         return "unknown";
    }
}

#endif
