# Tests

## Run them

On a Mac, as part of the build:

    packaging/macos/build.sh --test

Elsewhere, with your usual CMake options:

    python3 -m venv venv
    . venv/bin/activate
    pip install -r tests/requirements.txt
    cmake -S . -B build -DWITH_TESTS=ON
    cmake --build build
    ctest --test-dir build --output-on-failure

You also need `openssl`, `ssh-keygen` and `sshd` (part of macOS, or the package
openssh-server). Root is not needed. The servers listen on 127.0.0.1 only, on free
ports, and everything they use is in a temporary folder that is removed afterwards.
SSH uses a key made for that run.

`ctest` reports `transfer` as skipped if the Python packages or `sshd` are missing.
`build.sh --test` treats that as a failure.

## What they cover

| Test | Checks | Covers |
|---|---|---|
| `units` | 22 | Reading folder listings (Unix, Windows and MLSD), refusing paths as file names, MAC addresses |
| `transfer` | 184 | The real transfer code against five local servers |

`transfer` runs these on FTP with and without MLSD, FTPES, FTPS, and SCP on an SSH
server without SFTP:

- listing: size, type, time, links, hidden files
- download, upload and delete, with spaces, quotes, accents, a leading dash and an empty file
- resuming (FTP only), whole folders, new folder, rename, links that form a loop
- missing files and folders, canceling, and using the connection after that

And for safety:

- a self-signed certificate is not trusted by itself, and a changed one is refused
- FTPES never continues without encryption
- a wrong password is recognized
- a line break in a file name cannot smuggle in a second FTP command

`.github/workflows/macos.yml` runs all of this on a Mac, then opens the app, switches
between light and dark, and connects over RDP and FTP.

## Check by hand

There are no automated tests for the windows. After changing them, try:

1. Quick connect lists RDP, VNC, SSH, SFTP, SCP, FTP, FTPES, FTPS and SPICE.
2. Connect with FTPES to a server with a self-signed certificate. Remmina asks for the
   password and shows the certificate. After Yes, the files appear.
3. New folder, Rename, Download and Delete. Delete asks first.
4. Drop a file and a folder on the list. Both are uploaded.
5. Close the tab during a large download. The download stops and nothing crashes.
6. Set a MAC address under Behavior and choose Wake up. UDP port 9 receives 102 bytes:
   six times ff, then sixteen times the address.
7. Menu > Show server status: green for a server that is up, red for one that is down.
8. Shortcuts N, F, comma, W and Q with Cmd (Ctrl on Linux).
9. The same windows in the light and the dark theme.

Last done on 2026-12-30 on Linux, all as described, but Delete only as far as its question. The app
was also built, installed and used on a Mac with macOS 27 that day, but this list was not
gone through there. Worth a look on a Mac: dropping files from Finder, the Cmd shortcuts, Wake up, and the window
controls in the upper left corner.

Transfers were also checked by hand against vsftpd with `require_ssl_reuse=YES`. The
test servers cannot do that, so repeat it after changing TLS settings.

## Add a test

Tests are in `remmina_tests.c`, which includes `src/remmina_transfer_plugin.c` to reach
its static functions. Call `check(condition, &error, "what should be true")`. The servers
and their files are set up in `run_transfer_tests.py`.
