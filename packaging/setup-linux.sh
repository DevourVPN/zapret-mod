#!/bin/bash -p
set -euo pipefail
export PATH=/usr/sbin:/usr/bin:/sbin:/bin LC_ALL=C
umask 077

fail() { printf '%s\n' "$1" >&2; exit 1; }
[[ $# == 0 && $EUID == 0 ]] || fail 'Open Zapret in Devour and authorize network setup.'
uid=${PKEXEC_UID:-}
[[ $uid =~ ^[1-9][0-9]{0,4}$ ]] && (( uid <= 65535 )) && getent passwd "$uid" >/dev/null ||
    fail 'The authorized account needs a local UID between 1 and 65535.'

for tool in nft flock sha256sum; do
    command -v "$tool" >/dev/null || fail "The system command $tool is required for network setup."
done

payload=$(dirname -- "$(readlink -f -- "$0")")
storage=/var/lib/devour-zapret
run=/run/devour-zapret
version=v1.3.0
bundle="$storage/$uid/$version"
table="devour_zapret_u$uid"
nfqws_digest=f34615964d7321650197cd69d3f7cbfdaabe8118b5a0d57c6e41dccdff658999

ensure_root_directory() {
    local directory=$1 owner mode
    if [[ ! -e $directory && ! -L $directory ]]; then
        mkdir -m 0755 -- "$directory" 2>/dev/null || [[ -d $directory ]] ||
            fail "Could not create Zapret directory: $directory"
    fi
    [[ -d $directory && ! -L $directory ]] || fail "Unsafe Zapret directory: $directory"
    read -r owner mode < <(stat -c '%u %a' -- "$directory")
    [[ $owner == 0 ]] && (( (8#$mode & 0022) == 0 )) || fail "Unsafe Zapret directory: $directory"
}

ensure_root_directory "$storage"
ensure_root_directory "$run"
ensure_root_directory "$storage/$uid"
ensure_root_directory "$bundle"
ensure_root_directory "$bundle/nfq"
exec {lock_fd}>"$run/$uid.lock"
flock -w 15 -x "$lock_fd" || fail 'Another Zapret network setup is already running.'
queues=/proc/net/netfilter/nfnetlink_queue
if [[ -r $queues ]] && awk -v queue="$uid" '$1 == queue { found=1 } END { exit !found }' "$queues"; then
    fail 'The queue for this account is already in use. Stop that process before preparing Zapret.'
fi

staged_runtime=$(mktemp -- "$bundle/nfq/.nfqws.XXXXXXXX")
staged_profile=$(mktemp -- "$bundle/.general.XXXXXXXX")
staged_passthrough=$(mktemp -- "$bundle/.pass-through.XXXXXXXX")
staged_marker=$(mktemp -- "$run/.$uid.ready.XXXXXXXX")
cleanup() { rm -f -- "$staged_runtime" "$staged_profile" "$staged_passthrough" "$staged_marker"; }
trap cleanup EXIT

install -m 0700 -- "$payload/nfq/nfqws" "$staged_runtime"
printf '%s  %s\n' "$nfqws_digest" "$staged_runtime" | sha256sum --status -c - ||
    fail 'The bundled nfqws failed its integrity check.'
"$payload/grant-linux-access" "$uid" "$staged_runtime"

sed "s/^--qnum=@QUEUE@$/--qnum=$uid/" "$payload/profiles/general.conf" > "$staged_profile"
sed "s/^--qnum=@QUEUE@$/--qnum=$uid/" "$payload/profiles/general (Pass through).conf" > "$staged_passthrough"
chmod 0644 -- "$staged_profile" "$staged_passthrough"

mv -fT -- "$staged_runtime" "$bundle/nfq/nfqws"
mv -fT -- "$staged_profile" "$bundle/general.conf"
mv -fT -- "$staged_passthrough" "$bundle/general (Pass through).conf"

# Only this UID's outbound web traffic is eligible. Packets re-injected by
# nfqws carry its upstream mark. The kernel passes traffic when no worker is
# listening, including when Devour is closed. Touch only this module's table.
{
    if nft list table inet "$table" >/dev/null 2>&1; then
        printf 'delete table inet %s\n' "$table"
    fi
    cat <<RULES
table inet $table {
    chain output {
        type filter hook output priority mangle; policy accept;
        meta skuid $uid oifname != "lo" tcp dport { 80, 443 } meta mark & 0x40000000 == 0 counter queue num $uid bypass
    }
}
RULES
} | nft -f -

# nft rules live in the running kernel, so readiness is specific to this boot.
cat /proc/sys/kernel/random/boot_id > "$staged_marker"
chmod 0644 -- "$staged_marker"
mv -fT -- "$staged_marker" "$run/$uid.ready"
