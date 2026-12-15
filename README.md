# RemoteBird

**VNC & SSH client over [NetBird](https://netbird.io) for the M5Stack Cardputer ADV.**

RemoteBird turns the Cardputer ADV (ESP32-S3, 240×135 display, built-in keyboard) into a pocket
remote-access terminal. The device joins your NetBird network as a regular peer and can open VNC
desktops and SSH shells on other peers, with no port forwarding or public IP. Hosts outside the NetBird
network (in your LAN, routers, IP KVMs, NAS) are reached directly over Wi-Fi.

> **Cardputer ADV only.** The keyboard driver is written for the ADV's TCA8418 controller; the original
> Cardputer has a different keyboard and is not supported.

> **AI-generated.** The entire code base, documentation included, was written by AI coding agents
> (OpenAI Codex, then Anthropic Claude Code), driven by several dozen prompts from the author and debugged
> on a real Cardputer ADV. Review it accordingly before trusting it with your network.

> RemoteBird is an independent project. It is not affiliated with or endorsed by NetBird GmbH or M5Stack.

| | |
|---|---|
| ![VNC at 1:1](docs/vnc_1x1.png) | ![VNC at 2:1 with zoom frame and minimap](docs/vnc_2x1.png) |
| VNC at 1:1 | VNC at 2:1: the yellow frame is the next 1:1 view, the minimap shows where the content is |
| ![SSH terminal](docs/ssh.png) | ![Peer list](docs/peers.png) |
| SSH terminal (7×13 font) | Peer list with tunnel state |
| ![Main screen](docs/main.png) | ![Input field](docs/field.png) |
| Main screen | Input field with a cursor |
| ![Warning before an unencrypted VNC connection](docs/warning.png) | |
| Warning before a direct (unencrypted) VNC connection | |

The screenshots are rendered on a PC by the firmware's own drawing code (`tools/screenshots/make.sh`), with made-up data.

## Features

- **NetBird peer** built on [netbird-lite](https://github.com/insight-it-gmbh/netbird-esp32): WireGuard
  through the NetBird relay, inbound firewall from the NetBird access policies.
- **Direct connections:** VNC and SSH to addresses outside the NetBird network go over Wi-Fi, also while the
  relay is down (see [Direct connections](#direct-connections)).
- **VNC viewer** (RFB 3.8; ZRLE, Hextile, Raw) without a framebuffer, so tiles are drawn straight to the display:
  - zoom levels 1:1 and 2:1, plus a 4:1 overview while Alt+Tab is held;
  - minimap that shows where the content is, view that follows typing, mouse mode;
  - Quality, Fast and Gray colour modes, subpixel rendering at 2:1.
- **SSH client**:
  - curve25519-sha256, ssh-ed25519, chacha20-poly1305@openssh.com;
  - public key or password login, trust on first use for host keys;
  - xterm-compatible terminal with three font sizes and ISO 8859-2 characters.
- **Peer list** with the tunnel state; open VNC or SSH on a peer with one key.
- **Wi-Fi**: up to 8 profiles, network scan, and automatic login to simple captive portals ("accept the terms" free Wi-Fi).
- **Key menu** with keys the Cardputer lacks (Home, End, PgUp, Insert, …) and Windows shortcuts.
- Deployment through **M5Launcher**; settings are plain files on the SD card.

## Requirements

- M5Stack **Cardputer ADV** (not the original Cardputer) with [M5Launcher](https://github.com/bmorcelli/Launcher) and an SD card.
- A NetBird network (cloud or self-hosted) and a setup key.
- ESP-IDF 6.2 to build. Tested with the VNC servers x11vnc and TigerVNC (Xvnc), and with OpenSSH.

## Install without building

Download from [Releases](https://github.com/jose1711/remotebird/releases):

- `RemoteBird-vX.Y.Z.bin`: app image for M5Launcher. Copy it to the SD card and choose **SD → RemoteBird-….bin → Install**.
- `RemoteBird-vX.Y.Z-merged.bin`: full image with bootloader and partition table, for flashing over USB without M5Launcher:
  `esptool.py --chip esp32s3 write_flash 0x0 RemoteBird-vX.Y.Z-merged.bin`.
  M5Launcher accepts this image too.

On the first start the device asks for the Wi-Fi network, the management URL and the setup key, and saves them to the card.
You can also prepare the card on a PC with `./deploy.sh --no-build …` (see below) or write the files by hand.

## Peer whitelist (`PEERS.TXT`)

The NetBird client handles at most 8 peers of the network map; with a bigger network the server decides which
ones, and a host that is not among them is unreachable (`Host is unreachable`). `PEERS.TXT` on the card lists
peers that always get a slot: one IPv4 address or peer name per line (`homebox` matches `homebox.netbird.example`),
`#` starts a comment. The hosts in `VNC.TXT` and `SSH.TXT` are always included; others typed on the device are not, so list them here. The remaining slots are filled in the order of the network map.

## Quick start

1. Build and copy the firmware to the card. In M5Launcher enable USB SD mode, connect the
   Cardputer and run:

   ```sh
   ./deploy.sh --setup-key --management-url --wifi-profile
   ```

   The script builds the image, asks for the setup key, the management URL
   (e.g. `https://netbird.example.org:443`) and a Wi-Fi network, writes them to the card and copies
   the firmware as `RemoteBird.bin`. In M5Launcher choose **SD → RemoteBird.bin → Install → Launch**.
2. The device registers as peer **remotebird**. Allow it in your NetBird access policies to reach the
   VNC and SSH ports of your machines.
3. When the display shows **ONLINE**, press **V** for VNC, **S** for SSH or **P** for the peer list.

Settings missing on the card are asked for on the device. A setup key typed on the device is saved to `KEY.TXT`.
After the first successful registration, `KEY.TXT` can be deleted: the identity is kept in NVS.

### deploy.sh options

| Option | Effect |
|---|---|
| `--no-build` | copy the last built image |
| `--management-url` | save the management URL to `MGMT.TXT` |
| `--setup-key` | save a setup key to `KEY.TXT` |
| `--wifi-profile` | add or update a Wi-Fi network in `WIFI.TXT` |
| `--vnc-host` | default VNC server (host or `host:port`) in `VNC.TXT` |
| `--ssh-host` | default SSH target (`user@host[:port]`) in `SSH.TXT` |
| `--ssh-key` | create a dedicated SSH key on the card and print its public key |
| `--sd-identity` | keep the WireGuard key on the card (see Troubleshooting) |
| *path* | mount point of the card (default: `/run/media/$USER/1234-5678`) |

### Files on the SD card

All settings are in the `remotebird/` directory of the card (files in the card root from older versions are moved there automatically).

| File | Content |
|---|---|
| `MGMT.TXT`, `KEY.TXT` | management URL, setup key |
| `WIFI.TXT` | up to 8 lines `SSID<TAB>password` (empty password = open network) |
| `VNC.TXT`, `SSH.TXT` | default VNC server and SSH target |
| `ID_ED25519` | unencrypted OpenSSH private key for SSH login |
| `KNOWN.TXT` | SSH host keys (trust on first use) |
| `SUBPIX.TXT` | display subpixel layout chosen with Fn+X |
| `NBID.BIN` | optional WireGuard identity |
| `LOG.TXT` | event log (boots, sessions, memory, captive portal results) |
| `PORTAL.HTM` | the last captive portal page, for debugging |
| `SHOTS/` | screenshots (`SHOT0001.BMP`) and saved terminal text (`SSH0001.TXT`) |

Passwords, keys and the setup key are stored in plain text: keep the card safe.

## Controls

The side button **G0** means *back* everywhere: it closes VNC and SSH, leaves lists and menus and
cancels an input field (the old value stays). **Esc** (Fn+`) does the same. Error screens show the
whole message; **Enter** retries or edits the settings, **Esc/G0** goes back.

**Input fields** (addresses, passwords, SSH target) have a block cursor: Fn+, and Fn+/ move it,
Fn+; and Fn+. jump to the start and the end, Del deletes before the cursor and Fn+Del under it.
Tab shows or hides a password.

The Fn layer is the same in all modes: Fn+; . , / are arrows, Fn+` is Esc, Fn+Del is Delete,
Fn+1 … Fn+0, Fn+-, Fn+= are F1 … F12.

### Main screen

| Key | Action |
|---|---|
| W | Wi-Fi networks: scan, choose and save (also while the relay is not up yet) |
| V | VNC; the address comes from `VNC.TXT`, the password is asked once per boot (kept in RAM only). Works as soon as Wi-Fi is up |
| S | SSH to the target from `SSH.TXT`. Works as soon as Wi-Fi is up |
| P | peer list (needs the relay): name, NetBird IP, tunnel state (`*` = WireGuard up); **V**/**S** connect to the selected peer |

### Direct connections

An address inside the NetBird subnet always goes through the tunnel. Any other address is reached directly
over Wi-Fi, so VNC and SSH work for hosts in your LAN, and also when NetBird is down (wrong management URL,
relay unreachable). Addresses in `100.64.0.0/10` that the tunnel does not serve fail with
`Tunnel unavailable`: they are never sent over Wi-Fi.

- **Names:** a host can be an IPv4 address, the name of a NetBird peer (`homebox` or `homebox.netbird.example`,
  from the peer list) or a name that the DNS of the Wi-Fi network resolves. Peer names win over DNS names. A DNS
  lookup cannot be interrupted and may take several seconds. `.local` (mDNS) names are not supported.
- **WARNING: VNC is NOT encrypted outside the tunnel.** On a direct connection the screen contents, every key
  you type (including passwords) and the VNC login cross the network in the clear. Anyone on the same
  network can watch and record the session, capture what you type and take it over. VNC authentication
  itself is weak and its password can be recovered from a capture. Never use direct VNC on public,
  shared or untrusted Wi-Fi; use it only at home or on a network you control, or connect through NetBird.
  Before the first direct connection to a host the device shows a full-screen `VNC NOT ENCRYPTED` warning;
  **Enter** accepts the risk, **Esc** goes back. During the session the labels at the top get a `!` prefix.
- SSH is encrypted and needs no warning.
- `known_hosts` entries are stored as `ip:port`, so a LAN host whose DHCP address changes may report a
  changed host key.
- A LAN that itself uses `100.64.0.0/10` (for example Tailscale on the router) cannot be reached directly.

### VNC

| Keys | Action |
|---|---|
| Fn+Z | 1:1 → 2:1 (2×2 pixels averaged); in 2:1 zooms into the yellow frame |
| Fn+E / S / A / D | 1:1: move the view by a quarter screen; 2:1: move the frame |
| hold Fn (0.6 s) | minimap jump: Fn+arrows move the cyan frame, Fn+Enter jumps, releasing Fn cancels |
| Fn (tap) | shows the minimap, the 2:1 frame and the current mode (keyboard/mouse) |
| Fn+C | colour mode: Quality (16-bit) → Fast (256 colours) → Gray |
| Fn+X | subpixel calibration for 2:1 (choice saved to `SUBPIX.TXT`) |
| Fn+M | mouse mode on/off (the RGB LED is blue while on) |
| Fn+O | screenshot of the whole remote desktop to `SHOTS/SHOT0001.BMP` (16-bit BMP). The picture is requested in stripes of a few rows and written to the card one stripe at a time; the LCD does not update meanwhile, the label at the top shows the progress (`Saving 40%`). The size and duration go to `LOG.TXT` when the session ends |
| Fn+P | local crosshair at the pointer, for servers that do not draw the cursor |
| Fn+R | redraw |
| Fn+K | key menu: **KEYS** (Home, End, PgUp, PgDn, Insert, PrtScr, Pause, locks, Menu, Ctrl+Alt+Del, …) and **WINDOWS** (Win+L, Win+D, Win+E, Win+R, Win+Shift+S, …); Tab switches tabs, held Shift/Ctrl/Alt are applied |
| Fn+Q or G0 | close the viewer |
| Ctrl, Alt, Opt | held modifiers; Opt is Win (Super), tapped alone it opens Start |
| Alt+Tab | shows the desktop at 4:1 while Alt is held |

Shift is sent as a modifier with Tab, arrows, F-keys, Enter, Delete and with Ctrl/Win shortcuts
(Shift+Tab, Shift+arrow selection, Ctrl+Shift+T).

**Mouse mode:** ; . , / move the pointer (it accelerates while held, Shift moves by one pixel),
Enter is the left click, `'` the right click, `[` and `]` the wheel, `\` toggles dragging. Other keys type.
The view follows the pointer.

**Minimap:** after moving or zooming, the bottom-right corner shows the whole desktop for 1.5 s with
the current view in yellow. It shows *where the content is*: text and details are bright, large flat
areas dark, parts not loaded yet dark blue. After a key press the viewer watches the whole desktop for
1.5 s and moves the view to a small change outside it (usually the text cursor), so the view follows typing.

**Colour modes:** Fast and Gray transfer 8 bits per pixel, half the data. The mode is kept until reboot.

**Subpixels:** Fn+X shows the same text five ways: without subpixels, and with vertical or horizontal
RGB/BGR stripes. Choose the sharpest line without colour fringes.

The viewer reconnects every 3 s after a dropped connection (Esc stops it) and resumes after a Wi-Fi
outage. It needs about 25 KB of RAM, plus 43 KB for ZRLE. Without that much memory it falls back to Hextile.

### Emergency web browsing

The VNC viewer can double as a pocket browser: `tools/vnc-browser.sh` starts a separate X server
(TigerVNC `Xvnc`, port 5900) with a small Firefox window and a throw-away profile, without touching
your own desktop. Run it on any machine reachable from the Cardputer (over NetBird or Wi-Fi), then
connect with VNC to the address and password it prints:

```
tools/vnc-browser.sh [password] [width] [height]   # default: random password, 800 500
```

Close Firefox to stop the server. It needs `tigervnc` and `firefox`. Plain VNC is **not encrypted**,
so use it only over NetBird or on a LAN you control, never on public Wi-Fi, and do not type real
passwords into it otherwise. It also serves as a
quick way to test the viewer without a real desktop. The page is small: use 2:1 (Fn+Z) to
see more of it and mouse mode (Fn+M) to click.

### SSH

| Keys | Action |
|---|---|
| Enter, Del, Tab | Enter, Backspace, Tab |
| Ctrl+letter | control characters (Ctrl+C, Ctrl+D, …) |
| Alt+key | Meta (Esc prefix) |
| Shift/Ctrl + arrows | xterm modifier sequences |
| Fn+K | key menu |
| Fn+O | save the screen and the scrollback (the last 200 lines that scrolled off) as UTF-8 text to `SHOTS/SSH0001.TXT` |
| Fn+F | font: 7×13 (34×10) → 9×15 (26×9) → 5×8 (40×16); the server is told the new size |
| Fn+Q or G0 | close the session |

**Login:**
- **Key:** `./deploy.sh --no-build --ssh-key` creates `ID_ED25519` on the card and prints the public key for `~/.ssh/authorized_keys`.
- **Password:** asked when the key is missing or rejected, and kept in RAM until reboot.

**Host keys:** the host key is stored in `KNOWN.TXT` on first use. A changed key aborts the login with
**HOST KEY CHANGED**; delete the line from `KNOWN.TXT` if the change is expected.

**Supported algorithms:** curve25519-sha256 with strict key exchange, ssh-ed25519 host keys and
chacha20-poly1305@openssh.com, which OpenSSH and Dropbear offer by default. RSA-only servers and rekeying
are not supported. The first connection takes a few seconds because the cryptography runs in software.

**Terminal:** the terminal emulates a subset of xterm:
- 16, 256 and 24-bit colours;
- scrolling regions;
- the alternate screen for vim, less and htop.

Box drawing characters are shown as `+-|`, characters outside ISO 8859-2 without accents.

## Wi-Fi

- Before joining, the device scans and connects to the strongest network from `WIFI.TXT` that is in range, so
  absent networks are not waited for. A network that was in range but gave no IP address within 15 s is skipped
  on the next attempt in favour of another one in range. The same happens after a lost connection. Nothing is
  scanned while connected.
- If no stored network is seen in three scans in a row (for example a hidden SSID), the profiles are tried
  blind, one after another, each for 15 s.
- **W** scans for networks: `*` marks protected ones, **R** rescans. The choice is saved to `WIFI.TXT`.

**Captive portals:**
- After every new IP address the device requests `http://connectivitycheck.gstatic.com/generate_204`.
- If a portal intercepts the request, the device "clicks" for you. It submits the form with its defaults and ticked checkboxes, or follows a JavaScript `location.href`, a meta refresh or a login link. Then it checks the access again.
- Form fields that the page's script fills in with fixed values are sent with those values: `document.form.field.value = "…"` (also `document.forms[0]…`, `forms['name']…`, `elements['x']`, `getElementById('id')`), numbers, and `.checked = true/false`. This covers MikroTik hotspots with a built-in account, whose password the script hashes with `hexMD5(…)` (CHAP).
- Cisco Meraki click-through splash pages: the device opens the `base_grant_url` from the splash URL directly, so the splash page itself does not matter.
- The display shows **PORTAL ACCEPTED** or **PORTAL NOT PASSED**. The first portal page is saved to `PORTAL.HTM`.
- While the relay is down, the check is repeated every minute.
- Portal pages over HTTPS are fetched without verifying the certificate (portals often use self-signed ones).
- Portals that need a password, an SMS code, a social login or other script logic are not supported.

## Known issues

- **VNC screenshots (Fn+O) are slow.** A whole desktop takes a long time to save (minutes for a large one).
  The viewer has only a few KB of RAM to spare while VNC, Wi-Fi and NetBird run, so the picture is fetched and
  written in small stripes. This is a memory limit and will not get much faster. The label at the top shows the
  progress.

## Troubleshooting

- **`ESP_ERR_NVS_NOT_ENOUGH_SPACE` when NetBird starts:** deploy once with `--sd-identity`. The script
  creates `NBID.BIN` with a WireGuard private key, and the firmware uses it when NVS has no key. The device
  then needs the same card after every reboot.
- **Peers missing from the list:** netbird-lite handles at most 8 peers (`CONFIG_NBL_MAX_PEERS`).
- **VNC or SSH "TCP connect failed":**
  - check that the server runs;
  - check that a NetBird policy allows the device to reach the port;
  - check that the peer appears in the peer list.
- **Logs:** `LOG.TXT` records boots and every session. Each line has the duration, the lowest free heap,
  the Wi-Fi and relay state, and memory figures. The USB console prints the NetBird state every 5 s.

## Building

```sh
. $IDF_PATH/export.sh
idf.py build                                    # or ./deploy.sh
idf.py -p /dev/ttyACM0 flash monitor            # flash directly, without M5Launcher
```

`idf.py menuconfig` → **RemoteBird** can embed the Wi-Fi network, the management URL and the setup key in
the image. They end up in the local `sdkconfig`, which is not part of the repository. Files on the card
override what is missing at build time.

The `qemu/` project runs the network part on Espressif's QEMU with virtual Ethernet:

```sh
cd qemu && idf.py build && idf.py qemu monitor
```

## Credits and licences

RemoteBird is licensed under the [Apache License 2.0](LICENSE).

- [netbird-lite](https://github.com/insight-it-gmbh/netbird-esp32) by Insight-IT GmbH, Apache-2.0, with its
  third-party code listed in `components/netbird_lite/NOTICE`. The local changes are listed in
  `components/netbird_lite/MODIFICATIONS.md`.
- [TweetNaCl](https://tweetnacl.cr.yp.to/): public domain, used for ed25519 and X25519.
- X11 misc-fixed fonts: public domain. `tools/gen_fonts.py` converts them to `main/fonts.c`.
- The zlib decompressor (tinfl) is the copy in the ESP32-S3 ROM.
