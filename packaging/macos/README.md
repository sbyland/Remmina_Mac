# Remmina for macOS 27

A native (Quartz, no XQuartz) build of Remmina for Apple silicon Macs, with RDP,
VNC, SPICE, SSH, SFTP, SCP and FTP (plain, FTPES and FTPS).

## Build

You need [Homebrew](https://brew.sh) and Apple's Command Line Tools
(`xcode-select --install`). Keep this folder in a path without spaces.

    packaging/macos/build.sh --install

This installs the libraries, builds `dist/Remmina.app`, checks that every protocol
loads, and copies the app to `/Applications` (replacing any existing Remmina.app).
Leave out `--install` to only build it, and add `--test` to run the
[tests](../../tests/README.md) too. [CHANGELOG.md](../../CHANGELOG.md) lists what changed.

The app uses Homebrew's libraries, so it only runs on a Mac that has them. If it
stops opening after a `brew upgrade`, run the script again.

`.github/workflows/macos.yml` does the same on GitHub's macOS 27 runner. An app
downloaded from there also needs the libraries (see the `brew install` line in
`build.sh`) and, because it is not notarized, this once:

    xattr -dr com.apple.quarantine /Applications/Remmina.app

## Theme

Remmina follows the light or dark setting of macOS. To choose one yourself, use the
menu button > Theme, or Preferences > Appearance.

## File transfers

| Protocol | What it is | Default port |
|---|---|---|
| SFTP | File transfer over SSH. The best choice when the server has it. | 22 |
| SCP | For SSH servers without SFTP, such as routers and small NAS boxes. The server needs a normal shell with `ls`. | 22 |
| FTPES | FTP that switches to TLS after connecting. Never falls back to plain FTP. | 21 |
| FTPS | FTP with TLS from the first byte. | 990 |
| FTP | Not encrypted: the password and files can be read on the network. | 21 |

Drop files or folders on the list to upload them. The first time a server shows a
certificate macOS cannot verify, Remmina asks; it asks again if that certificate changes.

## Also in this build

- **Wake up**: enter the MAC address under Behavior in a profile, then right-click the
  connection. Works on your own network when the computer has Wake-on-LAN turned on.
- **Server status**: menu button > Show server status. Tries each saved server's port
  once a minute and shows a green or red dot. Off by default.
- **Shortcuts** in the main window: Cmd+N new, Cmd+F search, Cmd+, preferences,
  Cmd+W close, Cmd+Q quit.

## Differences from Linux

- Passwords are encrypted in Remmina's own files, not in the macOS Keychain.
- No tray icon, web browser plugin, Python plugins, X2Go or RDP printer sharing.
- The default host key is Right Ctrl, which MacBooks do not have. Change it in
  Preferences > Keyboard.
- macOS asks once for permission to reach the local network. If you decline,
  connections to local machines fail; change it in System Settings > Privacy &
  Security > Local Network.
