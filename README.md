# Zapret for Devour

English · [Русский](README.ru.md)

Zapret adds a profile panel to **Settings → Mods** in Devour with support for
the v4 mod manifest. The Windows x64 executable and Linux x86_64 AppImage
include the worker, the Zapret v72.13 packet processor and starter profiles.
The Windows package also includes WinDivert and the Cygwin runtime.
[Upstream Zapret release](https://github.com/bol-van/zapret/releases/tag/v72.13)

## Install and use

1. In Devour, install the [Zapret repository](https://github.com/DevourVPN/zapret-mod)
   from **Mods**, then select **Open mod**.
2. Select **Set up Windows networking** or **Set up Linux networking** and
   confirm the system authorization prompt. Setup provisions the files from
   the mod package. Devour and the panel worker run as your usual desktop user.
3. Select a profile and use **Start**. To switch while it is running, choose
another profile and select **Apply profile**. **Stop** stops the packet processor.

On Windows, setup starts an elevated engine session for this mod. The session
manages the bundled WinWS and WinDivert as profiles change. It ends when you
quit Devour or remove the mod. Driver compatibility depends on Windows' kernel
driver policy.

Linux setup requires nftables, NFQUEUE support and PolicyKit. The rule lets
traffic through while the worker is stopped. Run setup again if prompted after
a reboot. Devour stops the worker and its nfqws process on exit.

## Profiles and stability checks

**New profile** copies the selected profile into an editable one. Choose a name
and enter the supported arguments. Linux setup assigns the queue number used
in the starter profiles.

Set **Connection check URL** to an HTTPS endpoint that returns HTTP 2xx to
HEAD requests. **Find stable profile** runs three checks per profile and needs
at least two successes per candidate. The highest success count wins. If the
counts are equal, the previously active or selected profile is preferred.
The winner is applied and saved. Canceling or getting no eligible result
restores the previous state when possible.

## Build

Build the QtCore worker with CMake, a C++20 compiler and Qt 6.8 or later. Run
the controller tests as a standard user. Package the Linux worker with
`packaging/linux-appimage.sh` using the pinned upstream archive and AppImage
toolchain. The script's usage describes the required build inputs. Publish
the generated `ZapretMod-Linux-AMD64.AppImage` and record its SHA-256 in the
v4 manifest.

For Windows x64, stage the pinned runtime with `packaging/stage-windows-runtime.ps1`
and configure the static Qt/MSVC build with `-DZAPRET_WINDOWS_RUNTIME_ROOT=<staged-directory>`.
Publish `ZapretMod-Windows-AMD64.exe`, its SHA-256 and the corresponding source
archives. The pinned Windows sources and licenses are listed in
`packaging/windows-vendor-sources.json`.
