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
    if [[ -n ${virtqemud_pid:-} && -S "$scratch/runtime/libvirt/virtqemud-sock" ]]; then
        local vm
        while IFS= read -r vm; do
            [[ -z "$vm" ]] || vir destroy "$vm" >/dev/null 2>&1 || true
        done < <(vir list --name)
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

qemu-img create -q -f qcow2 "$images/history.qcow2" 32M
define_vm history "$images/history.qcow2"
vir snapshot-create-as history 'expanded-to-200G-&-updates'
vir snapshot-create-as history 'early-&-updates' 'Legacy description'
vir snapshot-create-as history late-updates
curl -fsS "$url/api/vms/history/snapshots" | python3 -c '
import json, sys
root = json.load(sys.stdin)
assert root["id"] == "expanded-to-200G-&-updates", root
assert [child["id"] for child in root["children"]] == ["early-&-updates"], root
assert root["children"][0]["children"][0]["id"] == "late-updates", root
'
vir snapshot-revert history 'expanded-to-200G-&-updates'
sleep 1
vir snapshot-create-as history a-later-branch
curl -fsS "$url/api/vms/history/snapshots" | python3 -c '
import json, sys
root = json.load(sys.stdin)
assert [child["id"] for child in root["children"]] == ["early-&-updates", "a-later-branch"], root
'
legacy_url="$url/api/vms/history/snapshots/early-%26-updates"
curl -fsS --request PUT --data-urlencode 'name=Early updates & packages' "$legacy_url" >"$scratch/detail"
rg -Fq 'Early updates &amp; packages' "$scratch/detail"
rg -Fq 'Legacy description' "$scratch/detail"
test "$(vir snapshot-current history --name)" = a-later-branch

operation 400 history snapshots name '   '
spaced_name=' Before + update & review / disk-only '
operation 200 history snapshots name "$spaced_name" --data-urlencode type=internal
spaced_id=$(vir snapshot-current history --name)
[[ "$spaced_id" =~ ^qswm-[0-9a-f-]{36}$ ]]
test -z "$(curl -fsS "$url/api/vms/history/orphan-check")"
snapshot_url="$url/api/vms/history/snapshots/$spaced_id"
curl -fsS "$snapshot_url" >"$scratch/detail"
rg -Fq 'Before + update &amp; review / disk-only' "$scratch/detail"
rg -Fq 'badge-internal' "$scratch/detail"
rg -Fq "snapshots/$spaced_id/edit" "$scratch/detail"
rg -Fq "snapshots/$spaced_id/revert-confirm" "$scratch/detail"
curl -fsS "$snapshot_url/edit" >"$scratch/edit"
rg -Fq "snapshots/$spaced_id" "$scratch/edit"
rg -Fq "name='name'" "$scratch/edit"
curl -fsS --request PUT --data-urlencode 'description=Review & update' "$snapshot_url" >"$scratch/detail"
rg -q 'Review &amp; update' "$scratch/detail"
rg -Fq 'Before + update &amp; review / disk-only' "$scratch/detail"
curl -fsS --request PUT --data-urlencode 'name=After the update' "$snapshot_url" >"$scratch/detail"
rg -Fq 'After the update' "$scratch/detail"
rg -Fq 'Review &amp; update' "$scratch/detail"
test "$(vir snapshot-current history --name)" = "$spaced_id"
curl -fsS "$snapshot_url/revert-confirm" >"$scratch/revert"
rg -Fq "snapshots/$spaced_id/revert" "$scratch/revert"
rg -Fq 'After the update' "$scratch/revert"
curl -fsS --request POST "$snapshot_url/revert" >"$scratch/revert"
rg -Fq 'After the update' "$scratch/revert"
curl -fsS --request DELETE "$snapshot_url" >/dev/null
test "$(vir snapshot-current history --name)" = a-later-branch
orphan_name=" Test orphan's snapshot "
qemu-img snapshot -c "$orphan_name" "$images/history.qcow2"
curl -fsS "$url/api/vms/history/orphan-check" >"$scratch/orphans"
rg -Fq ' Test orphan&#39;s snapshot ' "$scratch/orphans"
curl -fsS --request POST "$url/api/vms/history/orphan-cleanup" >"$scratch/cleanup"
rg -q 'Cleaned 1 orphan snapshot' "$scratch/cleanup"
test -z "$(curl -fsS "$url/api/vms/history/orphan-check")"

vir start history
live_name='Live checkpoint with spaces'
operation 200 history snapshots name "$live_name" --data-urlencode type=internal
live_id=$(vir snapshot-current history --name)
[[ "$live_id" =~ ^qswm-[0-9a-f-]{36}$ ]]
operation 200 history snapshots name "$live_name" --data-urlencode type=external
external_id=$(vir snapshot-current history --name)
[[ "$external_id" =~ ^qswm-[0-9a-f-]{36}$ && "$external_id" != "$live_id" ]]
curl -fsS "$url/api/vms/history/snapshots" | python3 -c '
import json, sys
def walk(node):
    yield node
    for child in node["children"]:
        yield from walk(child)
matches = {n["id"]: n["type"] for n in walk(json.load(sys.stdin)) if n["name"] == sys.argv[1]}
assert matches == {sys.argv[2]: "internal", sys.argv[3]: "external"}, matches
' "$live_name" "$live_id" "$external_id"
vir suspend history
operation 200 history snapshots name 'Paused checkpoint with spaces' --data-urlencode type=internal
test "$(vir domstate history)" = paused
vir destroy history
vir undefine history --snapshots-metadata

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
curl -fsS --request PUT --data-urlencode 'name=First disk checkpoint' "$url/api/vms/source/snapshots/first" >/dev/null

operation 200 source clone new_name copy
test "$(vir snapshot-current copy --name)" = second
test "$(vir snapshot-parent copy second)" = first
curl -fsS "$url/api/vms/copy/snapshots/first" >"$scratch/detail"
rg -Fq 'First disk checkpoint' "$scratch/detail"

qemu-img create -q -f qcow2 "$images/base/unrelated.qcow2" 32M
define_vm unrelated "$images/base/unrelated.qcow2"
vir snapshot-create-as unrelated first
source_snapshot="$url/api/vms/source/snapshots/first"
copy_snapshot="$url/api/vms/copy/snapshots/first"
curl -fsS --request PUT --data-urlencode 'name=Renamed on source' \
    --data-urlencode 'description=Source note' "$source_snapshot" >/dev/null
curl -fsS "$copy_snapshot" >"$scratch/detail"
rg -Fq 'Renamed on source' "$scratch/detail"
if rg -Fq 'Source note' "$scratch/detail"; then
    printf 'Description was synchronized with the name.\n' >&2
    exit 1
fi
curl -fsS --request PUT --data-urlencode 'name=Renamed on copy' "$copy_snapshot" >/dev/null
curl -fsS "$source_snapshot" >"$scratch/detail"
rg -Fq 'Renamed on copy' "$scratch/detail"
rg -Fq 'Source note' "$scratch/detail"
curl -fsS "$url/api/vms/unrelated/snapshots/first" >"$scratch/detail"
rg -Fq '<h3>first</h3>' "$scratch/detail"
vir undefine unrelated --snapshots-metadata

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
curl -fsS --request PUT --data-urlencode 'name=Renamed on descendant' \
    "$url/api/vms/reverted-copy/snapshots/first" >/dev/null
curl -fsS "$copy_snapshot" >"$scratch/detail"
rg -Fq 'Renamed on descendant' "$scratch/detail"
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
