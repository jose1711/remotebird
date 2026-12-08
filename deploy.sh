#!/usr/bin/env bash
set -eo pipefail

usage() {
    echo 'Usage: ./deploy.sh [--no-build] [--management-url] [--setup-key] [--wifi-profile] [--sd-identity] [--vnc-host] [--ssh-host] [--ssh-key] [SD_card_mount_point]'
}

fail() { echo "$*" >&2; exit 1; }

card_options=()
build=yes
write_url=no
write_key=no
write_vnc=no
write_ssh=no
ssh_key=no
card=
for arg in "$@"; do
    case "$arg" in
        --help|-h) usage; exit 0 ;;
        --wifi-profile|--sd-identity) card_options+=("$arg") ;;
        --no-build) build=no ;;
        --management-url) write_url=yes ;;
        --setup-key) write_key=yes ;;
        --vnc-host) write_vnc=yes ;;
        --ssh-host) write_ssh=yes ;;
        --ssh-key) ssh_key=yes ;;
        -*) usage >&2; exit 2 ;;
        *) [[ -z "$card" ]] || { usage >&2; exit 2; }; card=$arg ;;
    esac
done

project=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
image="$project/build/hardware/remotebird.bin"
if [[ -z "$card" ]]; then
    # Volume ID of the card that M5Launcher exposes in its USB SD mode.
    for root in "/run/media/$(id -un)" "/media/$(id -un)"; do
        if mountpoint -q -- "$root/1234-5678"; then
            card="$root/1234-5678"
            break
        fi
    done
    [[ -n "$card" ]] || fail 'Enable USB SD mode in M5Launcher and connect the card, or pass its mount point.'
fi

card=$(realpath -e -- "$card") || fail 'The card directory does not exist.'
mountpoint -q -- "$card" || fail "Not a mount point: $card"
[[ $(findmnt -rn -M "$card" -o FSTYPE) == vfat ]] || fail "The card must be FAT formatted: $card"
opts=$(findmnt -rn -M "$card" -o VFS-OPTIONS)
[[ ,$opts, != *,ro,* && -w "$card" ]] || fail "The card is mounted read-only: $card"

if [[ $build == yes ]]; then
    if ! command -v idf.py >/dev/null; then
        sdk=${IDF_PATH:-/opt/esp-idf}
        [[ -r "$sdk/export.sh" ]] || fail 'ESP-IDF not found. Activate ESP-IDF or use --no-build.'
        export "GIT_CONFIG_KEY_${GIT_CONFIG_COUNT:-0}=safe.directory"
        export "GIT_CONFIG_VALUE_${GIT_CONFIG_COUNT:-0}=$sdk"
        export GIT_CONFIG_COUNT=$(( ${GIT_CONFIG_COUNT:-0} + 1 ))
        source "$sdk/export.sh"
    fi
    idf.py -C "$project" -B "$project/build/hardware" build
fi
[[ -s "$image" ]] || fail "No built image: $image"

# Work on the card; the previous image is replaced only after the copy was verified.
cd -- "$card"
name=RemoteBird.bin
if [[ $write_url == yes ]]; then
    printf 'NetBird management server HTTPS URL (saved to MGMT.TXT): ' >&2
    IFS= read -r management_url || fail 'Could not read the URL.'
    valid_url() {
        local LC_ALL=C
        local pattern='^https://([A-Za-z0-9._-]{1,95})(:([0-9]{1,5}))?/?$'
        [[ ${#1} -le 127 && $1 =~ $pattern ]] || return 1
        local port=${BASH_REMATCH[3]:-443}
        (( 10#$port >= 1 && 10#$port <= 65535 ))
    }
    valid_url "$management_url" || fail 'Enter the HTTPS URL of the server, e.g. https://vpn.example.org:443.'
fi
if [[ $write_key == yes ]]; then
    printf 'NetBird setup key (saved to KEY.TXT): ' >&2
    IFS= read -r setup_key || fail 'Could not read the key.'
    if ! (export LC_ALL=C; [[ $setup_key =~ ^[!-~]{1,63}$ ]]); then
        fail 'The key must be 1 to 63 printable ASCII characters without spaces.'
    fi
fi
if [[ $write_vnc == yes ]]; then
    printf 'VNC server in the NetBird network as IP or IP:port (Enter = delete VNC.TXT): ' >&2
    IFS= read -r vnc_host || fail 'Could not read the address.'
    if [[ -n $vnc_host ]]; then
        valid_vnc() {
            local LC_ALL=C o
            [[ $1 =~ ^([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})(:([0-9]{1,5}))?$ ]] || return 1
            for o in 1 2 3 4; do (( 10#${BASH_REMATCH[o]} <= 255 )) || return 1; done
            [[ -z ${BASH_REMATCH[6]} ]] || (( 10#${BASH_REMATCH[6]} >= 1 && 10#${BASH_REMATCH[6]} <= 65535 ))
        }
        valid_vnc "$vnc_host" || fail 'Enter an IPv4 address, optionally with a port, e.g. 100.64.1.2:5901.'
    fi
fi
if [[ $write_ssh == yes ]]; then
    printf 'SSH target as user@IP or user@IP:port (Enter = delete SSH.TXT): ' >&2
    IFS= read -r ssh_host || fail 'Could not read the target.'
    if [[ -n $ssh_host ]]; then
        valid_ssh() {
            local LC_ALL=C o
            [[ $1 =~ ^[A-Za-z0-9._-]{1,32}@([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})(:([0-9]{1,5}))?$ ]] || return 1
            for o in 1 2 3 4; do (( 10#${BASH_REMATCH[o]} <= 255 )) || return 1; done
            [[ -z ${BASH_REMATCH[6]} ]] || (( 10#${BASH_REMATCH[6]} >= 1 && 10#${BASH_REMATCH[6]} <= 65535 ))
        }
        valid_ssh "$ssh_host" || fail 'Enter e.g. alice@100.64.1.2 or alice@100.64.1.2:2222.'
    fi
fi

write_setting() (
    local tmp
    tmp=$(mktemp -- ".nbconfig-XXXXXXXX")
    trap 'rm -f -- "$tmp"' EXIT
    printf '%s\n' "$2" >"$tmp"
    mv -fT -- "$tmp" "$1"
)
# Settings live in remotebird/ (earlier versions used the root of the card).
mkdir -p remotebird
for f in MGMT.TXT KEY.TXT WIFI.TXT WIFI.TMP WIFI.BAK VNC.TXT SSH.TXT SUBPIX.TXT ID_ED25519 KNOWN.TXT NBID.BIN PORTAL.HTM VNCLOG.TXT; do
    to=remotebird/$f
    [[ $f == VNCLOG.TXT ]] && to=remotebird/LOG.TXT
    if [[ -e $f && ! -e $to ]]; then mv -- "$f" "$to"; fi
done
cd remotebird
if (( ${#card_options[@]} )); then
    python3 "$project/tools/card_settings.py" "${card_options[@]}"
fi
if [[ $write_url == yes ]]; then write_setting MGMT.TXT "$management_url"; fi
if [[ $write_vnc == yes ]]; then
    if [[ -n $vnc_host ]]; then write_setting VNC.TXT "$vnc_host"; else rm -f -- VNC.TXT; fi
fi
if [[ $write_ssh == yes ]]; then
    if [[ -n $ssh_host ]]; then write_setting SSH.TXT "$ssh_host"; else rm -f -- SSH.TXT; fi
fi
if [[ $ssh_key == yes ]]; then
    command -v ssh-keygen >/dev/null || fail 'Creating the key needs ssh-keygen (OpenSSH).'
    if [[ ! -s ID_ED25519 ]]; then
        keydir=$(mktemp -d)
        ssh-keygen -q -t ed25519 -N '' -C remotebird -f "$keydir/key" || { rm -rf -- "$keydir"; fail 'Could not create the key.'; }
        cp -- "$keydir/key" .ID_ED25519.tmp && mv -fT -- .ID_ED25519.tmp ID_ED25519
        rm -rf -- "$keydir"
        echo 'A new SSH key was saved to the card as ID_ED25519 (private and unencrypted: keep the card safe).' >&2
    fi
    # FAT has no permissions (every file is 0644) and ssh-keygen refuses such a private key:
    # derive the public key from a private copy instead.
    keycopy=$(mktemp)
    chmod 600 -- "$keycopy"
    cat -- ID_ED25519 >"$keycopy"
    pub=$(ssh-keygen -y -P '' -f "$keycopy") || { rm -f -- "$keycopy"; fail 'ID_ED25519 is not an unencrypted ed25519 key.'; }
    rm -f -- "$keycopy"
    echo 'Public key of the device; add it to ~/.ssh/authorized_keys on the server:' >&2
    echo "$pub"
fi
if [[ $write_key == yes ]]; then
    write_setting KEY.TXT "$setup_key"
    unset setup_key
fi
cd -- "$card"
tmp=$(mktemp -- ".netbird-XXXXXXXX")
trap 'rm -f -- "$tmp"' EXIT
cp -- "$image" "$tmp"
sync -f "$tmp"
cmp -- "$image" "$tmp" || fail 'Verifying the copy failed.'
mv -fT -- "$tmp" "$name"
trap - EXIT
sync -f .
echo "Verified image: $card/$name"
echo "Eject the card and choose SD → $name → Install → Launch in M5Launcher."
