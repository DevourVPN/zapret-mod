# Zapret for Devour

English · [Русский](README.ru.md)

The mod provides a standalone profile manager for Windows x64 and Linux x64.
The manager owns its interface, settings, and the process it starts. It also
works when Devour is closed.

## Open the manager

1. In Devour with schema 3 companion support, open **Mods**
   and install this repository by its GitHub URL.
2. Select **Open mod** on the installed card. You can also launch
   `ZapretMod-Windows-AMD64.exe` or `ZapretMod-Linux-AMD64.AppImage` directly
   from this repository's release.
3. Choose the local Zapret bundle folder with **Browse**, select a profile and
   click **Start**.
4. To change a running profile, make a selection and click **Apply profile**.
   The manager shows the active profile separately and stops its own process
   when it closes.

The companion package contains the manager. On Windows, use an extracted
[Flowseal bundle](https://github.com/Flowseal/zapret-discord-youtube) containing
`bin/winws.exe`. Windows may request elevation for the local process. Bundles
built around `winws2.exe` use a different profile format.

## Linux bundle and profiles

Use a local [Zapret](https://github.com/bol-van/zapret) bundle with an actual
`nfq/nfqws` or `bin/nfqws` executable. Run Devour and the manager as your normal
desktop user. The host must already grant `nfqws` the network permissions it
needs and route traffic into the queue selected by the profile. The manager
leaves the host firewall and NFQUEUE setup to your system configuration.

Place `general.conf` or `general (Profile name).conf` in the bundle root, or
use **New** in the manager. Use one supported `--option=value` argument per line.
Lines beginning with `#` in a bundle file are comments. Every profile must
include `--qnum=N`, using the queue number configured on your system. Profile
content is passed to `nfqws` as arguments. The manager retains the child process
and controls it from the window. An X11 or Wayland desktop session is required.
If the session has no FUSE support, launch Devour with `APPIMAGE_EXTRACT_AND_RUN=1`
in its environment to let the AppImage extract itself temporarily.

## Find a stable profile

1. On Windows, run the **profile manager** as administrator from its EXE to
   compare several profiles without repeated Windows prompts. On Linux, compare
   profiles from the regular desktop session with `nfqws` already configured.
2. Open **Configure** and enter an HTTPS address that returns a direct
   HTTP 2xx response to HEAD requests.
3. Use **Find stable profile**. The manager runs one profile at a time and
   checks the address three times per profile. A profile needs at least two
   successful responses to qualify.

The highest success count wins. For equal counts, the manager prefers the
previously active profile, or the saved profile if the process was stopped.
The first remaining tied profile wins. The manager applies the winner and
saves it for the next start. If you cancel or no profile qualifies, it attempts
to restore the previous running profile. A previously stopped process stays
stopped.

While a profile is running, the manager displays connection-check results
for the configured address. A batch follows a successful start or profile
change. Later batches run about once per minute. Clearing the address turns
off the check.

## Custom profiles

Use **New** to copy the selected profile's arguments into a new profile.
You can change the name and supported processor arguments, then save and apply
the result. The manager stores custom profiles separately from the original
bundle files. On first launch it imports previous profile settings when
available.

## Build

Configure with CMake, MSVC x64 and a static Qt 6.8 or later build. Use the same
MSVC runtime linkage as the Qt build. Ninja example with a static MSVC runtime:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH=C:/Qt/static -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded
cmake --build build
ctest --test-dir build --output-on-failure
```

Build on Linux x86_64 with CMake, a C++20 compiler and Qt 6.8 or later. Run
controller tests as a standard user. Package the resulting
`ZapretMod-Linux-AMD64` with `packaging/linux-appimage.sh`, using a matching Qt
prefix, `patchelf`, ImageMagick, the AppImage packaging tool and its x86_64 type 2 runtime.

Publish `ZapretMod-Windows-AMD64.exe` and `ZapretMod-Linux-AMD64.AppImage` as
release assets. Update both companion hashes and tags in `devour-mod.json`.
