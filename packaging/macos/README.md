# Remmina for macOS 27

A native (Quartz, no XQuartz) build of Remmina for Apple silicon Macs, with RDP,
VNC, SPICE, SSH and SFTP.

## Build

You need [Homebrew](https://brew.sh) and Apple's Command Line Tools
(`xcode-select --install`). Keep this folder in a path without spaces.

    packaging/macos/build.sh --install

This installs the libraries, builds `dist/Remmina.app`, checks that every protocol
loads, and copies the app to `/Applications` (replacing any existing Remmina.app).
Leave out `--install` to only build it.

The app uses Homebrew's libraries, so it only runs on a Mac that has them. If it
stops opening after a `brew upgrade`, run the script again.

`.github/workflows/macos.yml` does the same on GitHub's macOS 27 runner. An app
downloaded from there also needs the libraries (see the `brew install` line in
`build.sh`) and, because it is not notarized, this once:

    xattr -dr com.apple.quarantine /Applications/Remmina.app

## Theme

Remmina follows the light or dark setting of macOS. To choose one yourself, use the
menu button > Theme, or Preferences > Appearance.

## Differences from Linux

- Passwords are encrypted in Remmina's own files, not in the macOS Keychain.
- No tray icon, web browser plugin, Python plugins, X2Go or RDP printer sharing.
- The default host key is Right Ctrl, which MacBooks do not have. Change it in
  Preferences > Keyboard.
- macOS asks once for permission to reach the local network. If you decline,
  connections to local machines fail; change it in System Settings > Privacy &
  Security > Local Network.
