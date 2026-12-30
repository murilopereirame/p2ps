# P2PS (powered by P2F)

A PS4 homebrew app that downloads files from a
[peer-to-file](https://github.com/murilopereirame/peer-to-file) server.
The download client is [p2f-lib](https://github.com/murilopereirame/p2f-lib),
the same C library that peer-to-file's apps use (as WebAssembly). This
repository is the PS4 app around it: screen, controller, queue.

From p2f-lib:

- Bearer token authentication.
- Resumable downloads. A stopped file keeps its bytes. The next try continues from that byte (HTTP `Range`).
- AES-256-CTR decrypt during the download. The key is ECDH-wrapped (P-256, HKDF-SHA256, AES-256-GCM).
- SHA-256 check of each finished file.
- HTTP or HTTPS (TLS 1.2). HTTPS checks the server certificate.
- Large files: the server reads and hashes a file once before it can send
  it, which takes minutes for a big file. The app shows "Server is preparing
  the file" and waits (Square stops it) instead of failing.

From this app: [installing a `.pkg` while it downloads](#install-while-downloading),
without saving it first, and an optional [WireGuard](#wireguard) tunnel to reach a server
that is only on your VPN.

## Layout

| Path | Contents |
|---|---|
| `ps4/` | The PS4 app: `main.c` (screens, controller, download queue), `gfx.c` (drawing) and `video_ps4.c` (the screen), `meta.c` (reads names and covers from packages on the server), `stream.c` and `install_ps4.c` (installs while downloading), `power_ps4.c` (power and launching), and `platform_ps4.c` (the p2f-lib platform hooks: random, DNS, sleep, clock). |
| `assets/`, `third_party/stb/` | The icon and the fonts; the image and font readers. |
| `wg/` | The WireGuard tunnel: the lwIP port, the WireGuard glue around wireguard-lwip, the `.conf` reader, and the p2f-lib network hooks. |
| `tests/wg/` | Desktop tests of the tunnel against wireguard-go (`run.sh`). |
| `p2f-lib/` | p2f-lib as a git submodule, pinned to one commit. `make` builds its PS4 library from source. |
| `scripts/fetch_deps.sh` | Checks out the submodule, fetches p2f-lib's own sources (mbedTLS, cJSON), lwIP and wireguard-lwip. |
| `Makefile` | PS4 build (`.pkg`). |
| `.github/workflows/build-pkg.yml` | CI: builds the `.pkg` on merges to `main`, on releases and on demand. |
| `.github/workflows/test.yml` | CI: the WireGuard tests on pull requests and merges to `main`. |

## Requirements

- A jailbroken PS4 with a homebrew enabler (for example GoldHEN).
- The [OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain) (tested with v0.5.2).
- `clang`, `ld.lld` and `llvm-ar` (LLVM). On macOS: `brew install llvm`.
- A peer-to-file server that the PS4 can reach over HTTP or HTTPS.

## Build

```sh
git clone --recurse-submodules https://github.com/murilopereirame/p2ps.git
cd p2ps
scripts/fetch_deps.sh                       # submodule + mbedTLS, cJSON, lwIP, wireguard-lwip
export OO_PS4_TOOLCHAIN=/path/to/PS4Toolchain
make                                        # -> IV0000-PTOF00001_00-P2FDOWNLOADER000.pkg
```

`make` builds `p2f-lib/build/ps4/libp2f.a` first. To try a p2f-lib change,
edit or check out another commit inside `p2f-lib/` and run `make` again.

### CI

`.github/workflows/build-pkg.yml` builds the `.pkg` on every merge to `main`,
on every pull request, on every published GitHub release, and when started by hand (Actions ->
"Build PS4 pkg" -> Run workflow; you can name a p2f-lib branch to build
against). The `.pkg` is always a workflow artifact. Builds from `main` also
update the [`latest` pre-release](../../releases/tag/latest), and a release
build attaches `p2f-ps4-<tag>.pkg` to its release.

`.github/workflows/bump-version.yml` ("Bump version", run by hand) is
separate: it raises `VERSION` in the `Makefile` (the app version the PS4
shows, `XX.YY`), commits that to `main` and tags the commit `v<version>`. Pick `minor` (1.00 -> 1.01),
`major` (1.07 -> 2.00), or type an exact version. Locally:
`scripts/bump_version.sh minor`.

To release: run "Bump version", then publish a release from the new tag
(for example `v1.01`).

`PkgTool.Core` (from the toolchain) needs OpenSSL **1.1**. If the build stops with
"No usable version of libssl was found", put `libssl.so.1.1` and `libcrypto.so.1.1`
on `LD_LIBRARY_PATH` (Linux) or use the toolchain's Docker image.

## Tests

The client tests (desktop build of the library against a mock server: resume,
connection loss, checksum, HTTPS, DNS, large-file preparing) are in p2f-lib:
`make test` there.

The WireGuard tunnel is tested on the desktop: `tests/wg/run.sh` builds the
same tunnel code for Linux and runs it against
[wireguard-go](https://git.zx2c4.com/wireguard-go) (the reference WireGuard,
in userspace, no root needed) with a mock server behind it. It checks a
20 MB download through the tunnel, a DNS name served inside the tunnel,
addresses outside `AllowedIPs`, a preshared key, a wrong key and a broken
`.conf`. It needs Go, Node 20+ and `python3-cryptography`.

## Use on the PS4

1. Install the `.pkg` and start the app once. The app writes `/data/p2f/config.ini`.
2. Edit the file (for example over FTP):
   ```ini
   url   = https://files.example.com     # or http://10.0.0.1:8000
   token = p2f_...
   dest  = /data/p2f/downloads
   # ca  = /data/p2f/ca.pem              # optional, see "HTTPS" below
   # dns = 1.1.1.1                       # optional, see "Host names" below
   # wireguard = /data/p2f/wg.conf       # optional, see "WireGuard" below
   # retry_expire = 600                  # optional, see "Retries" below
   # connections = 4                     # optional, see "Speed" below
   # auto_install = 1                    # optional, see "Install while downloading"
   ```
   Make the token on the server with `node src/server/cli.ts add-token <user> <name>`.
3. Start the app again.

L1 and R1 switch between the file list and the queue. The strip at the
bottom always shows the download or install in progress and what comes next.

The panel on the right shows the item under the cursor. For a `.pkg` that is
its cover, name, version, title ID, size and the space left after installing.
The app reads these from the package on the server, after the cursor rests on
it for a moment. The first time, the server has to hash the whole file before
it can send anything, so the details of a large package can take a while; the
panel says so. Covers and names are kept in `/data/p2f/covers` (at most
512 files, safe to delete).

File list:

| Button | Action |
|---|---|
| Up / Down | Move the cursor (hold to repeat). |
| Left / Right | Move one page. |
| X | Open a folder, or add a file to the queue. |
| Triangle | Add the current folder to the queue. |
| O | Go to the parent folder. |
| Square | Pause the current download (the bytes stay on disk). |
| Options | Refresh the list. |
| R2 | [Install](#install-while-downloading) the `.pkg` under the cursor while it downloads, or every `.pkg` in the folder under the cursor. |
| L2 | Choose a [mount](#mounts) of the server. |
| R1 | Show the queue. |
| R3 | Choose what to do [when the queue is finished](#when-the-queue-is-finished) (also in the queue). |

Queue (every item, in order, with its state: waiting, downloading, paused,
failed or done):

| Button | Action |
|---|---|
| Up / Down, Left / Right | Move the cursor / one page. |
| X | Pause the item, or resume a paused or failed one (it continues where it stopped). |
| Square | Cancel: take the item out of the queue (stops it if it is downloading; the bytes already on disk stay). |
| Triangle | Download this item next. |
| L2 / R2 | Move the item up / down. |
| Options | Clear the finished items. |
| O or L1 | Back to the file list. |

The app retries a failed download and resumes each time (see "Retries" below).
The unfinished queue is kept in `/data/p2f/queue.txt`, so paused and waiting
items are still there when you start the app again.
The log is in `/data/p2f/p2f.log`.

### Mounts

If the server shares several folders ("mounts") with your account, the name of
the open one is at the top right of the file list. L2 opens the menu to
choose another; the queue can hold items from all of them. P2PS starts in the
one you chose last (kept in `/data/p2f/mount.txt`), else in the one that the
server's admin set for you, else in the server's default one. Options reads
the list of mounts again too.

### When the queue is finished

R3 (press the right stick) opens a menu with what to do once the queue is
finished: nothing, exit P2PS, enter rest mode, turn off, restart, launch an
installed app or game, or launch an item of the queue.

- It counts down 30 seconds first, with a notification. O stops it; adding
  something to the queue puts it off until that is done too.
- It happens once. After that the menu is back at "Do nothing".
- A paused item is not finished, so it holds this back. A failed one does not.
- Only an install can be launched from the queue, not a download. If it fails
  or is taken out of the queue, nothing happens.
- Turning off or restarting ends the jailbreak on most setups.
- If the PS4 refuses, the screen and a notification say so.

### Install while downloading

R2 on a `.pkg` installs it straight from the server: the PS4's own installer
reads the package from the app while the app downloads, checks and decrypts
it. The `.pkg` is never saved, so only the installed game takes space.

- R2 on a folder queues every `.pkg` in it and its subfolders. Updates and
  DLC let the other packages in the queue go first, so that their game is
  there before them.
- With `auto_install = 1` in `config.ini`, X on a `.pkg` does the same. X on
  other files, and Triangle on a folder, still download.
- Only whole packages work (PS4 packages). Merge a split package (`_0.pkg`,
  `_1.pkg`, ...) first. Game folders and disk images cannot be installed
  this way; download them.
- **Keep the app open and in front until it says "Installed".** The installer
  gets its data from the app.
- A dropped connection is retried while the installer waits. An install
  cannot be paused, and one that was interrupted (the app was closed, the
  PS4 went to rest mode) starts again from the beginning.
- Every piece is checked before the installer gets it (SHA-1 of the encrypted
  piece, from the server's torrent).
- The server must be a version that sends piece hashes (any with download
  repair).

### HTTPS

- The app trusts the Mozilla CA list (118 roots, built in). A certificate from
  Let's Encrypt or another public CA works with no extra setup.
- For a private CA or a self-signed certificate, copy the CA (or the
  self-signed certificate) as PEM to the PS4 and set `ca = /data/p2f/ca.pem`.
  Then the app trusts only that file.
- The certificate must name the host in `url` (DNS name or IP address).
- The PS4 clock must be correct. A wrong date makes valid certificates fail.
- TLS 1.2 only. Nginx, Caddy, Traefik and Cloudflare accept TLS 1.2 by default.
- The CA list is part of p2f-lib (`scripts/gen_ca_bundle.py` there).

### Host names (DNS)

The app finds the server address in this order:

1. An IP address in `url` needs no lookup. An IPv6 address goes in brackets:
   `http://[2001:db8::1]:8000`.
2. If `dns` is set, the app asks only that DNS server.
3. Else the PS4 system resolver.
4. If that fails, the app asks the DNS servers in the PS4 network settings directly.

The system resolver finds only IPv4 addresses. A host that has only an IPv6
address is found by `dns` or step 4. IPv6 also needs a console network that
has it.

The result is kept for 5 minutes. If no step works, the error shows the reason
for each step (for example `NXDOMAIN` or `no answer`).
If the name exists only in your LAN or VPN, set `dns` to the DNS server that knows it.

### WireGuard

The app can reach the server through a WireGuard tunnel, for example a
server that is only on your home VPN. The PS4 cannot create a VPN
interface, so the tunnel runs inside the app (WireGuard over a userspace
TCP/IP stack) and only the app's own connections use it.

1. Make a peer for the PS4 on your WireGuard server and export its
   `wg-quick` config (the same file you would import on a phone).
2. Copy it to the PS4, for example `/data/p2f/wg.conf`, and add
   `wireguard = /data/p2f/wg.conf` to `config.ini`.
3. Set `url` to the server's address inside the VPN, for example
   `http://10.0.0.5:8000`.

```ini
[Interface]
PrivateKey = ...
Address    = 10.66.0.2/32
DNS        = 10.66.0.1           # optional: names in url are looked up here
MTU        = 1420                # optional

[Peer]
PublicKey           = ...
PresharedKey        = ...         # optional
Endpoint            = vpn.example.com:51820
AllowedIPs          = 10.66.0.0/24, 10.0.0.0/24
PersistentKeepalive = 25          # optional
```

- The screen header shows the tunnel: "WireGuard up: ... (last packet Ns
  ago)" or "WireGuard: connecting to ...".
- Only addresses in `AllowedIPs` go into the tunnel; others use the normal
  network. `AllowedIPs = 0.0.0.0/0` sends all IPv4 through it; a server
  with only an IPv6 address is reached outside the tunnel.
- With `DNS`, host names in `url` are looked up through the tunnel first,
  then the normal way.
- One `[Peer]`, IPv4 only (IPv6 entries are skipped). `ListenPort` is optional.
- If the handshake does not finish within 15 s the download fails with
  "no WireGuard handshake with ..." (wrong key, endpoint or port blocked).
- An error in the file stops the app at start with the reason; fix the
  file or remove the `wireguard` line.

### Notes

- Keep the app in the foreground. The PS4 suspends apps in the background.
- A USB drive is at `/mnt/usb0`. FAT32 cannot keep files larger than 4 GB. Use exFAT.
- The font (Figtree) has Latin characters. Others, such as Japanese, show as `?`.

## Retries

When a download fails with an error that can be retried (network drop,
timeout, server busy), the app waits 2, 4, 8 ... up to 30 seconds and resumes
where it stopped. Each failed try counts for `retry_expire` seconds (default
600, 10 minutes) and then expires, so the retry count goes back down over
time. The item is marked failed only when 8 tries fail within that time. A
long download with a failure now and then keeps going; a server that is down
gives up after a few minutes. The download panel shows `Retries N/8` and when
the next one expires. Set `retry_expire = 0` to never expire tries (the old
behaviour: 8 tries in total).

## Speed

A file is downloaded over 4 connections at the same time, because a single
one often does not fill a long or busy path (or the WireGuard tunnel). Set
`connections` in `config.ini` to 1 to 16 to change that; each needs 8 MiB of
memory while a file downloads. More does not help when the download already
fills your line. Installs while downloading always use 4.

## Library

See [p2f-lib](https://github.com/murilopereirame/p2f-lib) (`include/p2f.h`).
To move to a new p2f-lib version:

```sh
git -C p2f-lib fetch --tags && git -C p2f-lib checkout v0.4.0
git add p2f-lib && git commit -m "Use p2f-lib 0.4.0"
```

## Licenses

- This code: MIT (same as p2f-lib).
- p2f-lib bundles mbedTLS (Apache-2.0), cJSON (MIT) and the Mozilla CA list
  (MPL-2.0); see its `THIRD_PARTY.md`. The font is Figtree (SIL Open Font License 1.1,
  `assets/fonts/OFL.txt`). `third_party/stb/` (stb_image, stb_truetype) is
  public domain.
- The WireGuard tunnel uses lwIP (BSD-3-Clause) and wireguard-lwip
  (BSD-3-Clause); `wg/wireguardif.c` is a changed copy of the latter's
  file, with its license header kept.
- `libc.prx`, `libSceFios2.prx` and `right.sprx` come from the OpenOrbis toolchain at build time. They are not in this repository.

