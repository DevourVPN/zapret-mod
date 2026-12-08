# Zapret for Devour

English · [Русский](README.ru.md)

The mod provides a standalone Windows x64 profile manager for an extracted
[Flowseal bundle](https://github.com/Flowseal/zapret-discord-youtube) containing
`bin/winws.exe`. The manager owns its interface, settings, and the process it
starts. It also works when Devour is closed.

## Open the manager

1. In a Windows release of Devour with schema 3 companion support, open **Mods**
   and install this repository by its GitHub URL.
2. Select **Open mod** on the installed card. You can also launch
   `ZapretMod-Windows-AMD64.exe` directly from this repository's release.
3. Choose the extracted bundle folder with **Browse**. Select a profile
   and click **Start**. Windows may request elevation for the local process.
4. To change a running profile, make a selection and click **Apply profile**.
   The manager shows the active profile separately and stops its own process
   when it closes.

The manager reads profiles from the chosen local bundle. The companion package
contains the manager only. Bundles built around `winws2.exe` use a different
profile format.

## Find a stable profile

1. To compare several profiles, run the **profile manager** as administrator
   from its EXE. This lets it start profiles without repeated Windows prompts.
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
You can change the name and supported `winws` arguments, then save and apply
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

The Windows output is `ZapretMod-Windows-AMD64.exe`. Publish it as a release
asset and update the companion hash and tag in `devour-mod.json`.
