#!/usr/bin/env bash
# Optional regression test for external snapshot relocation and deletion.
set -euo pipefail
cd "$(dirname "$0")/.."

scratch=$(mktemp -d /tmp/qswm-test.XXXXXX)
images=$(mktemp -d "${QSWM_TEST_TMP:-/tmp}/qswm-images.XXXXXX")
mkdir "$scratch/runtime" "$scratch/config" "$scratch/cache" "$scratch/data"

session_env=(
    "XDG_RUNTIME_DIR=$scratch/runtime"
    "XDG_CONFIG_HOME=$scratch/config"
    "XDG_CACHE_HOME=$scratch/cache"
    "XDG_DATA_HOME=$scratch/data"
)
vir() {
    env "${session_env[@]}" virsh -c qemu:///session "$@"
}

cleanup() {
    local result=$?
    if [[ $result -ne 0 ]]; then
        cat "$scratch/server.log" "$scratch/virtqemud.log" 2>/dev/null || true
    fi
    for pid in ${server_pid:-} ${virtqemud_pid:-}; do
        kill "$pid" 2>/dev/null || true
        wait "$pid" || true
    done
    rm -r -- "$scratch" "$images"
}
trap cleanup EXIT

env "${session_env[@]}" virtqemud >"$scratch/virtqemud.log" 2>&1 &
virtqemud_pid=$!
for attempt in {1..50}; do
    [[ -S "$scratch/runtime/libvirt/virtqemud-sock" ]] && break
    sleep .1
done

define_vm() {
    local vm=$1 disk=$2 device_xml=${3:-}
    cat >"$scratch/domain.xml" <<XML
<domain type='qemu'>
  <name>$vm</name>
  <memory unit='MiB'>32</memory>
  <vcpu>1</vcpu>
  <os><type arch='x86_64'>hvm</type></os>
  <devices>
    <disk type='file' device='disk'>
      <driver name='qemu' type='qcow2'/>
      <source file='$disk'/>
      <target dev='vda' bus='virtio'/>
    </disk>
    $device_xml
  </devices>
</domain>
XML
    vir define "$scratch/domain.xml"
}

port=$(python3 -c 'import socket; sock = socket.socket(); sock.bind(("127.0.0.1", 0)); print(sock.getsockname()[1])')
env "${session_env[@]}" ./build/qswm --uri qemu:///session --port "$port" \
    --static-dir static --dirty-state "$scratch/state.json" >"$scratch/server.log" 2>&1 &
server_pid=$!
url="http://127.0.0.1:$port"
for attempt in {1..50}; do
    curl -fsS "$url/api/ping" >/dev/null 2>&1 && break
    sleep .1
done

operation() {
    local expected=$1 vm=$2 action=$3 field=$4 value=$5 uuid status
    shift 5
    uuid=$(vir domuuid "$vm")
    status=$(curl -sS --max-time 30 -o "$scratch/response" -w '%{http_code}' \
        -H 'X-QSWM-VM-Operation: 1' --data-urlencode "uuid=$uuid" \
        --data-urlencode "$field=$value" "$@" "$url/api/vms/$vm/$action")
    if [[ "$status" != "$expected" ]]; then
        cat "$scratch/response"
        printf '\nExpected HTTP %s, got %s\n' "$expected" "$status"
        return 1
    fi
}

clone_form() {
    local vm=$1
    curl -fsS "$url/api/vms/$vm/clone/form?uuid=$(vir domuuid "$vm")"
}

mkdir "$images/base" "$images/overlays"
base="$images/base/source.qcow2"
first="$images/overlays/first.qcow2"
second="$images/overlays/second.qcow2"
qemu-img create -f qcow2 "$base" 32M
define_vm source "$base"
clone_form source >"$scratch/form"
if rg -q 'name="tpm"' "$scratch/form"; then
    printf 'Unexpected TPM selector for a VM without a TPM.\n' >&2
    exit 1
fi
vir snapshot-create-as source first --disk-only --atomic --diskspec "vda,file=$first"
qemu-io -f qcow2 -c 'write -P 0x5a 0 512' "$first"
vir snapshot-create-as source second --disk-only --atomic --diskspec "vda,file=$second"
qemu-io -f qcow2 -c 'write -P 0x5c 512 512' "$second"

operation 200 source clone new_name copy
test "$(vir snapshot-current copy --name)" = second
test "$(vir snapshot-parent copy second)" = first
define_vm peer "$base"
operation 409 source delete confirm_name source
rg -q 'also used by peer' "$scratch/response"
vir undefine peer
operation 200 source delete confirm_name source
test ! -e "$base"
test ! -e "$first"
test ! -e "$second"

# The original files are gone. Reads must reach both layers in the clone.
copy="$images/overlays/copy/1.qcow2"
qemu-io -f qcow2 -c 'read -P 0x5a 0 512' -c 'read -P 0x5c 512 512' "$copy"
vir snapshot-revert copy first

# Libvirt can discard the second overlay while keeping the second snapshot.
operation 200 copy clone new_name reverted-copy
test "$(vir snapshot-current reverted-copy --name)" = first
operation 200 reverted-copy delete confirm_name reverted-copy
operation 200 copy delete confirm_name copy
test ! -e "$images/overlays/copy"

if [[ ${QSWM_TEST_TPM:-0} == 1 ]]; then
    state="$images/tpm-state"
    mkdir "$state"
    qemu-img create -f qcow2 "$images/tpm.qcow2" 32M
    define_vm tpm-source "$images/tpm.qcow2" \
        "<tpm model='tpm-crb'><backend type='emulator' version='2.0'><source type='dir' path='$state'/></backend></tpm>"
    vir start tpm-source
    vir destroy tpm-source
    test -s "$state/tpm2-00.permall"
    vir snapshot-create-as tpm-source with-tpm --disk-only --atomic \
        --diskspec "vda,file=$images/tpm-overlay.qcow2"

    clone_form tpm-source >"$scratch/form"
    rg -q 'value="new" selected' "$scratch/form"
    rg -q 'value="none"' "$scratch/form"
    rg -q 'BitLocker recovery key' "$scratch/form"
    operation 409 tpm-source clone new_name missing-choice
    rg -q 'Choose New TPM or No TPM' "$scratch/response"
    test ! -e "$images/missing-choice"
    operation 400 tpm-source clone new_name invalid-choice --data-urlencode tpm=invalid

    operation 200 tpm-source clone new_name fresh-tpm --data-urlencode tpm=new
    operation 200 tpm-source clone new_name no-tpm --data-urlencode tpm=none
    vir dumpxml fresh-tpm >"$scratch/fresh.xml"
    vir snapshot-dumpxml fresh-tpm with-tpm >"$scratch/fresh-snapshot.xml"
    vir dumpxml no-tpm >"$scratch/none.xml"
    vir snapshot-dumpxml no-tpm with-tpm >"$scratch/none-snapshot.xml"
    for xml in "$scratch/fresh.xml" "$scratch/fresh-snapshot.xml"; do
        rg -q "<tpm model='tpm-crb'>" "$xml"
        if rg -Fq "$state" "$xml"; then
            printf 'Source TPM path leaked into %s.\n' "$xml" >&2
            exit 1
        fi
    done
    if rg -q '<tpm ' "$scratch/none.xml" "$scratch/none-snapshot.xml"; then
        printf 'TPM device remained in the clone without a TPM.\n' >&2
        exit 1
    fi

    source_state=$(sha256sum "$state/tpm2-00.permall")
    vir snapshot-revert fresh-tpm with-tpm
    vir start fresh-tpm
    vir destroy fresh-tpm
    vir snapshot-revert no-tpm with-tpm
    vir start no-tpm
    vir destroy no-tpm
    operation 200 fresh-tpm delete confirm_name fresh-tpm
    operation 200 no-tpm delete confirm_name no-tpm
    test "$(sha256sum "$state/tpm2-00.permall")" = "$source_state"
fi
printf 'VM storage integration passed.\n'
