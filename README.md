<p align="center">
  <img src="https://lumen-emu.com/assets/lumen-icon.webp" width="144" height="144" alt="Lumen Emu icon">
</p>

<h1 align="center">Lumen Emu</h1>

<p align="center"><strong>Console worlds. New horizons.</strong></p>

Experimental **PS4 and PS5 emulation for Android and iOS/iPadOS**, with a **macOS (Apple Silicon) version in development**, by **GS-Soft**. This page presents the full Lumen Emu application, including its dashboard, alongside the public emulator-core sources.

<p align="center">
  <a href="https://lumen-emu.com"><strong>Official website</strong></a> ·
  <a href="https://github.com/gs-soft-it/lumen-emu/releases/download/v0.1.8-spike-fexlab/lumenemu-0.1.8-spike-fexlab-v12-github.apk"><strong>Download Android APK</strong></a> ·
  <a href="#ios-and-ipados"><strong>iOS requirements and compatibility</strong></a> ·
  <a href="https://lumen-emu.com/support/"><strong>Support development</strong></a> ·
  <a href="#compatibility"><strong>Compatibility list</strong></a> ·
  <a href="#prepare-the-source"><strong>Build the cores</strong></a>
</p>

Lumen builds on **[shadPS4](https://github.com/shadps4-emu/shadPS4)**, through [shadps4-arm64](https://github.com/zenithblue-oss/shadps4-arm64), **[Kyty](https://github.com/InoriRus/Kyty)** and **[KytyPS5](https://github.com/KytyPS5/KytyPS5)**. Their copyrights, licences, provenance records and individual source notices remain applicable. Lumen is an independent derivative and is not endorsed by those projects.

## The application and dashboard

Lumen Emu brings PS4 and PS5 software into one Android library. Its dashboard provides the application interface, while the two generations run in separate runtime processes. The application is free, with no ads or in-app purchases; contributions to development are voluntary.

| Feature | Application experience |
| --- | --- |
| Dashboard and library | Import and browse prepared PS4 and PS5 content in one Android interface. |
| Touch controls | Shared controls with one virtual joystick, an opaque menu and a centred 16:9 game surface. |
| Physical controllers | Compatible Bluetooth and USB-C gamepads; DualSense and Xbox Series X\|S controllers have been tested by the developer. |
| Graphics drivers | Custom Turnip drivers for compatible Snapdragon/Adreno devices, preliminary selectable PanVK support for compatible Mali devices, and the system Vulkan driver. |
| Included benchmark | SUCCI, a homebrew demo benchmark, helps assess the phone's performance and shows the active graphics driver in its result. |

Development now includes **experimental Mali GPU support**, alongside the existing Snapdragon/Adreno work. The Android package includes **JimVulkan PanVK r8**, selected automatically on detected compatible Mali devices unless the user has saved a different valid choice. The system driver remains available as a manual option. On supported Snapdragon/Adreno 8xx devices, the recommended configuration uses **Turnip Mojo/Bionic for PS4** and the bundled **Turnip Banners for PS5**; either Turnip driver can also be selected explicitly. Custom-driver support depends on the GPU, Android version and kernel driver interface. A custom-driver loading failure stops startup rather than silently selecting another driver. See the [GPU compatibility notes](#gpu-and-device-compatibility) below.

**The macOS (Apple Silicon) application remains in development.**

### App preview

<p align="center">
  <a href="https://lumen-emu.com/index.html#preview"><img src="https://lumen-emu.com/assets/screenshots/lumen-library.webp?v=20261023-realme" width="960" alt="Lumen Emu Android dashboard showing the PS4 and PS5 library"></a>
</p>

*Dashboard captured on a realme GT 8 Pro 5G (RMX5210), Android 16, on 23 October 2026. These images show the full application; its dashboard sources are not included in the public core snapshot.*

<details>
<summary>View the Astro Bot captures</summary>

![Astro Bot title screen, with 8.0 FPS visible](https://lumen-emu.com/assets/screenshots/astro-bot-title.webp)

*Title screen: 8.0 FPS visible.*

![Astro Bot opening sequence, with 2.0 FPS visible](https://lumen-emu.com/assets/screenshots/astro-bot-opening.webp)

*Opening sequence: 2.0 FPS visible.*

![Astro Bot close-up, with 2.0 FPS visible](https://lumen-emu.com/assets/screenshots/astro-bot-closeup.webp)

*All captures were taken on the same phone on 23 October 2026. Individual frames are not an average FPS measurement or evidence of normal playability.*

</details>

### SUCCI benchmark

The Android package includes **SUCCI** to test the phone's performance. Its indicative thresholds are **35 FPS or higher: playable**, **20–34 FPS: almost playable**, and **below 20 FPS: boots only**. These thresholds apply to the benchmark and do not predict the same performance in other games.

### Content and hardware

The application reads **already-extracted ROMs**; it does not open, extract or install PKG files. Prepare content you are legally authorised to use before selecting its library folder. No commercial games, firmware, BIOS files or keys are provided. See the [content requirements and responsible-use information](https://lumen-emu.com/legal/).

The **GitHub 0.1.8 APK** uses **direct filesystem reads for local game folders**, shared by the PS4 and PS5 runtimes. Grant Android's **all-files access**, then use Lumen's quick folder browser to select the parent folder containing your extracted games. Files are used in place, without a mandatory private copy. The selected folder, settings and saves from earlier direct-access GitHub releases are preserved.

The **Google Play channel** uses a separate storage flow: choose a source with Android's folder picker, select the games to add, then copy or move them into the app's private library. Content verification and source deletion are separate options, initially off. Existing games are not overwritten. Keep a backup: uninstalling the app removes games stored in its private space. The GitHub APK linked here uses direct folder access.

Keep the selected storage available while using it; a missing permission or unavailable root does not silently switch to another library.

Use a suitably powerful device with adequate cooling, and stop if it becomes excessively hot or shows a temperature warning. Android gaming consoles have not yet been tested. See the [hardware guidance](https://lumen-emu.com/legal/#hardware-safety).

## Compatibility

[iPhone 15 Pro game reports](#iphone-15-pro-game-reports) · [Android game reports](#game-reports)

### GPU and device compatibility

| GPU family | Driver options | Current scope |
| --- | --- | --- |
| Qualcomm Adreno / Snapdragon | System Vulkan, bundled Mojo/Bionic and Banners | Recommended configuration: Mojo/Bionic for PS4 and Banners for PS5 on supported Adreno 8xx devices; compatibility still varies by GPU, driver and game. |
| ARM Mali, including Mali-G57 | Bundled JimVulkan PanVK r8 selected automatically on compatible devices; System remains selectable | **Preliminary, experimental support.** Initial device work used an Ulefone Note 16 Pro with Unisoc T606 / Mali-G57 MC1 and Android 13. |
| Other or unidentified GPUs | System Vulkan | Device-specific testing is required; no general compatibility claim. |

Initial development tests on the Mali-G57 device, using a Debug build, reached the SUCCI menu with both the system driver and the selected bundled PanVK driver; a PanVK 3D benchmark run also completed. These results are separate from verification of the release APK and do not establish broad PS4/PS5 game playability. PanVK requires a compatible Mali/kernel interface; a Mali model name alone does not guarantee that a custom driver will load. Shader and Vulkan feature support remain game-specific. The PS5 shader work also improves handling of supported subgroup sizes and checks optional GPU capabilities only where needed.

### Game reports

**20 Android game reports · 16 playable · 2 almost playable · 2 boots only**

Updated 21 November 2026. The 17 games recorded from the [official compatibility list](https://lumen-emu.com/compatibility/) on 4 November appear alongside three developer reports covering West of Dead on realme GT 8 Pro, and ABZÛ and The Pathless on Xiaomi 12. Each row identifies the device and build used when available.

| Game | Platform | Game version | Title ID | Reported status | Test device | Tested Lumen version | Report source |
| --- | --- | --- | --- | --- | --- | --- | --- |
| ABZÛ | PS4 | `01.00` | `CUSA03364` | 🟢 Playable | Xiaomi 12 · Android 15 | 20 Nov development build | Developer · 20 November 2026 |
| Anglerfish | PS5 | `02.000.000` | `PPSA19779` | 🟢 Playable | OnePlus Ace 3 Pro | `0.1.6-spike-fexlab` · code 7 | Community |
| Astro Bot | PS5 | `01.018.000` | `PPSA21564` | 🔴 Boots only | realme GT 8 Pro (RMX5210) | `0.1.0-spike-fexlab` · code 1 | Developer |
| Balatro | PS5 | `01.015.000` | `PPSA21402` | 🟢 Playable | OnePlus Ace 3 Pro | `0.1.6-spike-fexlab` · code 7 | Community |
| BALL x PIT | PS5 | `01.301.000` | `PPSA31872` | 🟢 Playable | OnePlus Ace 3 Pro | `0.1.6-spike-fexlab` · code 7 | Community |
| Bloodborne | PS4 | `01.00` | `CUSA03173` | 🟡 Almost playable | realme GT 8 Pro (RMX5210) | `0.1.0-spike-fexlab` · code 1 | Developer |
| Brotato | PS4 | `1.02` | Not reported | 🟢 Playable | OnePlus Ace 3 Pro | `0.1.6-spike-fexlab` | Community |
| Cat Quest III | PS5 | `01.000.001` | `PPSA15065` | 🟡 Almost playable | realme GT 8 Pro (RMX5210) | `0.1.0-spike-fexlab` · code 1 | Developer |
| Dreaming Sarah | PS5 | `01.000.000` | `PPSA02929` | 🟢 Playable | realme GT 8 Pro (RMX5210) | `0.1.0-spike-fexlab` · code 1 | Developer |
| God of War Sons of Sparta | PS5 | Not reported | Not reported | 🟢 Playable | realme GT 8 Pro (RMX5210) | `0.1.6-spike-fexlab` · code 7 | Developer |
| Greak: Memories of Azur | PS5 | `01.003` | `PPSA02849` | 🟢 Playable | OnePlus Ace 3 Pro | `0.1.6-spike-fexlab` · code 7 | Community |
| Hollow Knight Silksong | PS5 | `0.1.000.010` | `PPSA12544` | 🟢 Playable | OnePlus Ace 3 Pro | `0.1.6-spike-fexlab` · code 7 | Community |
| Hollow Knight Voidheart Edition | PS5 | `01.000.002` | `PPSA34971` | 🟢 Playable | OnePlus Ace 3 Pro | `0.1.6-spike-fexlab` · code 7 | Community |
| Hotline Miami 2: Wrong Number | PS4 | `1.0` | `CUSA00368` | 🟢 Playable | OnePlus Ace 3 Pro | `0.1.6-spike-fexlab` · code 7 | Community |
| Minecraft | PS5 | `01.044.000` | `PPSA17221` | 🔴 Boots only | realme GT 8 Pro (RMX5210) | `0.1.0-spike-fexlab` · code 1 | Developer |
| Minecraft: PlayStation 4 Edition | PS4 | `01.00` | `CUSA00265` | 🟢 Playable | realme GT 8 Pro (RMX5210) | `0.1.0-spike-fexlab` · code 1 | Developer |
| Super Meat Boy | PS4 | `01.02` | `CUSA03454` | 🟢 Playable | realme GT 8 Pro (RMX5210) | `0.1.0-spike-fexlab` · code 1 | Developer |
| The Pathless | PS4 | `01.00` | `CUSA14330` | 🟢 Playable | Xiaomi 12 · Android 15 | 20 Nov development build | Developer · 20 November 2026 |
| West of Dead | PS4 | `01.00` | `CUSA16142` | 🟢 Playable | realme GT 8 Pro (RMX5210) | Not specified in latest report | Developer · 4 November 2026 |
| Worms W.M.D. | PS4 | `01.11` | `CUSA04022` | 🟢 Playable | realme GT 8 Pro (RMX5210) | `0.1.0-spike-fexlab` · code 1 | Developer |

The original eight developer reports use Lumen `0.1.0-spike-fexlab` (version code 1), on a realme GT 8 Pro 5G with Snapdragon 8 Elite Gen 5, 16 GB RAM / 512 GB storage and Android 16. The historical report date is 23 October 2026; the tested emulator build was confirmed on 24 October.

The seven community reports added on 4 November use a OnePlus Ace 3 Pro with Snapdragon 8 Gen 3 and Lumen `0.1.6-spike-fexlab` (version code 7). Brotato is an earlier community report on the same phone model with Android 16; its emulator version code and title ID were not supplied. God of War Sons of Sparta is a developer report on the realme GT 8 Pro (RMX5210), Android 16, with Lumen `0.1.6-spike-fexlab` (version code 7); its exact game version and title ID were not supplied. [Watch the God of War test](https://youtu.be/V7MtZf0P_Dw).

West of Dead is developer-reported playable on the realme GT 8 Pro (RMX5210), Android 16, as confirmed on 4 November 2026. The latest playability report does not identify an exact emulator build.

On Xiaomi 12, **ABZÛ** resumed a saved game and ran for 4 minutes 23 seconds of swimming, diving and turning. In **The Pathless**, Continue loaded the beach and frames continued to appear during a 129-second observation. Both games exited through the in-game menu.

- **Playable:** reported playable in the submitted test. Issues may remain; completion and flawless performance are not guaranteed.
- **Almost playable:** runs with noticeable slowdown and is not yet comfortably playable.
- **Boots only:** starts, but performance is too low for normal play.

These are developer and community reports, not independent certification. The initial reports do not provide measured FPS or completion coverage. Results can change with device, driver, game version, settings and emulator build. SUCCI benchmark thresholds are separate from these game reports.

To contribute a report, use the [website report form](https://lumen-emu.com/compatibility/#report) or email [info@lumen-emu.com](mailto:info@lumen-emu.com). Include the game and exact version, device and Android version, emulator build, observed behaviour and reproduction steps. Screenshots and crash logs are useful; remove personal information and do not send game files or keys.

## Support development

**[Contribute on Ko-fi](https://ko-fi.com/M4J429BFNH)** · **[Official support page](https://lumen-emu.com/support/)**

Voluntary contributions help fund development and additional test smartphones, so we can investigate chipset-specific issues and improve Snapdragon/Adreno and experimental Mali compatibility. Useful compatibility reports are another way to help.

A contribution does not guarantee a requested feature, game or device compatibility, priority or a delivery date. Contributions support ongoing development; they do not purchase games or access to copyrighted content.

## Public source scope

The emulator-core sources are public at [gs-soft-it/lumen-emu](https://github.com/gs-soft-it/lumen-emu), starting from a snapshot exported on 23 October 2026 without the original project's Git history. Each export records its source revision and the changes included from the development checkout. [Current source snapshot](SOURCE_SNAPSHOT.json)

Included: emulator engines, CPU translation and virtual memory, rendering, native host bridges, build scripts, dependency locks, local patches, tests and licence records. Runtime input, IME and in-game guest dialogs remain part of the core.

The Lumen dashboard, game-library UI, Android application activities, resources and Gradle packaging, Qt desktop frontend, UIKit application and application packaging are excluded. There is no `lumen_dashboard` target. Native Android entry points still need a host application to supply their window, input and lifecycle callbacks, as well as the Java document-provider callbacks when using the Android document-filesystem bridge.

| Path | Contents |
| --- | --- |
| `source/gen4` | PS4 engine, direct FEX integration and native runtime |
| `source/gen4/gen5` | PS5 engine, compatibility import and FEX integration |
| `source/emulator`, `source/lib`, `source/cpu` | Shared and retained runtime, CPU and host components |
| `android/app/src/main/cpp` | Android native libraries and host interfaces |
| `macos`, `_Build` | Darwin FEX adapters, patches and platform build helpers |
| `source/licenses`, `LICENSES.md`, `NOTICE` | Licences, provenance and dependency records |

[SOURCE_SNAPSHOT.json](SOURCE_SNAPSHOT.json) records the export selection and excluded application files. Some inherited integration notes describe the original application's workflows; this README defines the public snapshot's scope.

## Android download

**[Download Lumen Emu 0.1.8 for Android](https://github.com/gs-soft-it/lumen-emu/releases/download/v0.1.8-spike-fexlab/lumenemu-0.1.8-spike-fexlab-v12-github.apk)** · [Release notes](https://github.com/gs-soft-it/lumen-emu/releases/tag/v0.1.8-spike-fexlab)

Build 12 includes the full dashboard and the PS4 and PS5 runtimes. It runs on ARM64 devices with Android 13 (API 33) or later and targets API 36. Grant all-files access and choose the folder containing your extracted games. The app reads them in place.

This release improves PS4 startup and crash recovery, adds 720p/1080p and game-audio settings, and lists ABZÛ and The Pathless as Playable on Android. On Xiaomi 12 with Android 15, an in-place update preserved all nine games and the selected folder. The bundled Succi demo rendered frames and exited to the library. [Full changelog](CHANGELOG.md)

The public repository contains the core snapshot described above. Anyone may request the complete corresponding source for this APK, including its Android dashboard, from GS-Soft under the [written source offer](https://github.com/gs-soft-it/lumen-emu/releases/download/v0.1.8-spike-fexlab/SOURCE-OFFER.txt).

APK SHA-256

```text
0965bd56f85a2f657ab4bd2042fa15d5a437b19636d465dd8875de1dcdde824a
```

[Download checksums](https://github.com/gs-soft-it/lumen-emu/releases/download/v0.1.8-spike-fexlab/SHA256SUMS.txt) · [Download the changelog](https://github.com/gs-soft-it/lumen-emu/releases/download/v0.1.8-spike-fexlab/CHANGELOG.txt)

## iOS and iPadOS

The experimental iOS app targets **ARM64 iPhone and iPad devices** and has a minimum deployment version of **iOS/iPadOS 17.4**. It uses **FEX with JIT** for PS4 and PS5 CPU emulation and **native Metal** for graphics. The dashboard includes touch controls and the SUCCI benchmark. In Settings, use **Choose library folder…** to select a folder in Files containing your extracted games. Lumen reads them in place.

**[Download the 0.1.0 build 6 IPA for AltStore Classic](https://github.com/gs-soft-it/lumen-emu/releases/download/v0.1.0-ios-build6/LumenEmu-iOS-0.1.0-build6-arm64.ipa)** · [Release notes](https://github.com/gs-soft-it/lumen-emu/releases/tag/v0.1.0-ios-build6) · [SHA-256 checksums](https://github.com/gs-soft-it/lumen-emu/releases/download/v0.1.0-ios-build6/SHA256SUMS.txt)

### iPhone 15 Pro game reports

These five games were reported as **Playable** on an **iPhone 15 Pro**. Build 6 shows the rating on each library card and identifies the test device in the game details. Other title IDs display **Not tested** until an iOS report is available.

| Game | Console | Title ID | iPhone 15 Pro |
| --- | --- | --- | --- |
| Brotato | PS4 | `CUSA40582` | 🟢 Playable |
| Minecraft: PlayStation 4 Edition | PS4 | `CUSA00265` | 🟢 Playable |
| Super Meat Boy | PS4 | `CUSA03454` | 🟢 Playable |
| Dreaming Sarah | PS5 | `PPSA02929` | 🟢 Playable |
| God of War: Sons of Sparta | PS5 | `PPSA28997` | 🟢 Playable |

Brotato, Super Meat Boy and Dreaming Sarah were tested with development build 3 on iOS 27.2. The Minecraft and God of War reports identify the phone model only. The Minecraft entry applies specifically to the PS4 edition.

### Install the IPA with AltStore Classic

1. Install and run AltServer on a Mac or Windows PC. Connect your unlocked iPhone by USB and tap **Trust** if asked. In AltServer, choose **Install AltStore**, select your iPhone, and sign in with your Apple Account. [macOS setup](https://faq.altstore.io/altstore-classic/how-to-install-altstore-macos) · [Windows setup](https://faq.altstore.io/altstore-classic/how-to-install-altstore-windows)
2. If prompted, trust your Apple Account's developer profile in **Settings → General → VPN & Device Management**. Then turn on **Settings → Privacy & Security → Developer Mode**, restart, and confirm after unlocking. [Apple's Developer Mode guide](https://developer.apple.com/documentation/xcode/enabling-developer-mode-on-a-device)
3. Download the IPA to **Files** on your iPhone. Leave AltServer running and keep the iPhone connected over USB, or use the same Wi-Fi network after setting up Wi-Fi sync. In **AltStore Classic → My Apps**, tap **+** and select the IPA. If prompted, choose **Keep App Extensions** so Lumen can use its built-in JIT helper. Open Lumen when installation finishes. [AltServer connection guide](https://faq.altstore.io/altstore-classic/altserver)

If you use a free Apple Account, open **My Apps → Refresh All** with AltServer reachable before the seven-day signing period expires. [AltStore app refresh guide](https://faq.altstore.io/altstore-classic/your-altstore)

### Enable JIT on iPhone

1. On your computer, open `idevice_pair` and select your unlocked, trusted iPhone over USB. Choose **Remote pairing**, click **Create**, then **Save to file…**. Copy the saved record to **Files** on your iPhone. Keep it private because it contains pairing credentials. [Pairing tool and USB instructions](https://github.com/jkcoxson/idevice_pair/tree/v1.1.0#over-usb)
2. In Lumen, go to **Settings → On-device JIT → Set up on-device JIT… → Import pairing file…** and select the record. This screen should show **Pairing: stored securely on this iPhone** and **Signing: supports JIT**. The signing check requires the `get-task-allow` entitlement.
3. Install and open LocalDevVPN on the iPhone. Join a Wi-Fi network and tap **Connect**. Allow the VPN configuration and local network access if prompted. You can open the VPN from Lumen's JIT setup screen. [LocalDevVPN on the App Store](https://apps.apple.com/app/id6755608044)
4. Return to Lumen and tap **Play** on a game or the included SUCCI demo. Wait for **Starting JIT** to finish. After restarting Lumen, keep LocalDevVPN connected and tap **Play** again to prepare JIT for the new session. If pairing stops working, create and import a fresh record.

The built-in JIT flow was tested on an iPhone 15 Pro running iOS 27.2 with an earlier development-signed build. Simulator checks for build 6 covered the five dashboard ratings, loading both FEX runtime frameworks and preparing JIT for each console. Installation via AltStore Classic, JIT after re-signing and gameplay on a physical device remain unverified for the build 6 IPA.

## Prepare the source

Use Git, Python 3, CMake 3.25 or newer, Ninja and a suitable native/cross C/C++ toolchain. The Gen4 engine uses C++23; the macOS dependency workflow calls for Python 3.12 or newer. Apple targets require Xcode and its platform SDKs. Android FEX requires an NDK supporting API 33; the optional QEMU dependency closure requires API 35 or newer.

```sh
git clone https://github.com/gs-soft-it/lumen-emu.git lumen-core
cd lumen-core
python3 tools/prepare_source_dependencies.py
python3 tools/prepare_source_dependencies.py --check
```

On Windows, use `python` if that is your Python command. The bootstrap restores the exact FEX and Sirit revisions and required nested dependencies from [source-dependencies.lock.json](source-dependencies.lock.json), without fetching upstream test corpora. `--check` validates existing pins, origins and clean worktrees without downloads. Existing modified checkouts are preserved and reported, rather than reset.

Gen4 also needs its platform dependency set, prepared below. Its default cache is the sibling directory `../lumen-deps/gen4`; `--cache` changes that location, and `LUMEN_GEN4_DEPS_DIR` must then point to its `sources` directory.

**FFmpeg is a separate build input.** Supply a static package built for the target architecture and ABI, with `include/libavcodec/avcodec.h` and `lib/libavformat.a`, `libavcodec.a`, `libswscale.a`, `libavutil.a`, `libavfilter.a` and `libswresample.a`. The source bootstrap does not build that package. Preserve the exact FFmpeg source, configuration and licence records for your build; see [the recorded FFmpeg source information](source/licenses/ps5/FFmpeg/SOURCE.txt).

## Build entry points

The commands below reflect the checked-in CMake targets and scripts. They are development build recipes, not a claim of successful clean builds on every platform. Replace `/absolute/path/...` with your own toolchain/package paths. Use a separate build directory for each platform, ABI and configuration.

### macOS Apple Silicon

Run from a native arm64 macOS shell. The FEX path requires 16 KiB host pages, a thin arm64 build and the macOS 12.0 deployment baseline. It does not support Rosetta configuration or a universal/x86_64 macOS build. Gen4 uses the native Metal adapter; its child build imports the parent's built Metal archives.

```sh
python3 source/gen4/tools/prepare_dependencies.py --platform macos
cmake -S . -B build/macos -G Ninja \
  -DCMAKE_C_COMPILER=/usr/bin/clang \
  -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_SYSROOT=macosx \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=12.0 \
  -DLUMEN_BUILD_PS4=ON -DLUMEN_BUILD_PS5=ON \
  -DLUMEN_GEN4_FFMPEG_PREBUILT_DIR=/absolute/path/ffmpeg-macos-arm64 \
  -DLUMEN_PS5_FFMPEG_PREBUILT_DIR=/absolute/path/ffmpeg-macos-arm64
cmake --build build/macos --target lumen_gen4_runtime --parallel 4
cmake --build build/macos --target lumen_ps5_runtime --parallel 4
```

The PS4 executable is `build/macos/gen4/lumen_gen4_runtime`; the full PS5 child build produces `build/macos/ps5-full/kyty_emulator`. The PS5 target uses [build-full-kyty.sh](source/gen4/gen5/tools/build-full-kyty.sh) and verifies its FEX linkage. These are native runtimes, with no Lumen dashboard or app bundle.

### Android ARM64

Configure the native entry point directly, without Gradle. The FEX path accepts `arm64-v8a` and API 33 or newer; builds including QEMU require API 35 or newer. The example selects the direct PS5 FEX path; the PS4 runtime also uses direct FEX. The direct FEX runtime currently requires 4 KiB host pages: 16 KiB ELF segment alignment does not establish support for a 16 KiB-page Android device.

```sh
python3 source/gen4/tools/prepare_dependencies.py --platform android
cmake -S android/app/src/main/cpp -B build/android-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=/absolute/path/android-ndk/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-33 \
  -DANDROID_STL=c++_shared \
  -DCMAKE_BUILD_TYPE=Release \
  -DLUMEN_ANDROID_FULL_RUNTIME=ON -DLUMEN_ANDROID_FEXCORE_LAB=ON \
  -DLUMEN_PS5_DIRECT_FEX=ON \
  -DFFMPEG_PREBUILT_DIR=/absolute/path/ffmpeg-android-arm64
cmake --build build/android-arm64 \
  --target lumen_android_gen4_build lumen_android_ps5 --parallel 4
```

The PS4 library is staged at `build/android-arm64/gen4-stage/arm64-v8a/liblumen_android_gen4.so`; the PS5 target produces `liblumen_android_ps5.so` in its CMake output tree. Additional JNI glue is available as `lumen_android_spike`. These libraries alone are not an Android application. Optional AdrenoTools support needs the separately prepared, verified source closure described by [prepare-ps5-adrenotools.py](android/scripts/prepare-ps5-adrenotools.py).

For PS4 HTTPS, the native bridge looks up `verifyHttpsPeer` on the active SDL activity. Include the [Android trust helper](android/app/src/main/java/it/gssoft/lumenemu/spike/Gen4HttpsTrust.java) in your host app. Place the following method in your SDL activity in the same Java package, `it.gssoft.lumenemu.spike`. Keep the method name and signature when enabling code shrinking.

```java
public static boolean verifyHttpsPeer(byte[] hostname, byte[][] certificates) {
    return Gen4HttpsTrust.verify(hostname, certificates);
}
```

### iOS ARM64 components

The public iOS entry point provides the PS4 and PS5 FEX runtime frameworks and separate CPU and virtual-memory components. The frameworks require a host application to provide lifecycle and JIT setup. Building the complete app and packaging an IPA requires the UIKit shell and packaging inputs described in the [source scope](#public-source-scope).

The framework build requires CMake 3.25+, Ninja, Xcode with the iPhoneOS SDK, and Python 3.12+. Prepare the pinned Gen4 dependencies and use the iPhoneOS FFmpeg package produced by the [iOS FFmpeg build script](source/gen4/gen5/tools/BuildIOSFfmpeg.py). Set the FFmpeg path to the resulting `install` directory.

```sh
python3 source/gen4/tools/prepare_dependencies.py --platform ios
cmake -S . -B build/ios-frameworks -G Ninja \
  -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=iphoneos \
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=17.4 \
  -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
  -DCMAKE_BUILD_TYPE=Release -DLUMEN_WITH_IOS_RUNTIME=ON \
  -DLUMEN_IOS_FFMPEG_PREBUILT_DIR=/absolute/path/ffmpeg-ios/install
cmake --build build/ios-frameworks --target lumen_ios_fex_frameworks
```

This produces `LumenPS4Runtime.framework` in `build/ios-frameworks/ios-ps4-fex` and `LumenPS5Runtime.framework` in `build/ios-frameworks/ios-ps5-fex`. For Simulator, use a separate build directory and an `iphonesimulator` FFmpeg package and SDK.

For the standalone CPU and VM components on macOS with the iPhoneOS SDK:

```sh
cmake -S source -B build/ios-core -G Ninja \
  -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=iphoneos \
  -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_BUILD_TYPE=Release \
  -DLUMEN_WITH_IOS_RUNTIME=OFF
cmake --build build/ios-core \
  --target lumen_x64_cpu_backend lumen_apple_virtual_memory --parallel 4
```

`lumen_ios_bootstrap` is an additional synthetic executable probe, not a game compatibility test or a replacement for the omitted window/input integration.

### Windows and Linux

The source retains Windows x64 and Linux code and legacy build helpers in `_Build`. Windows has a pinned Gen4 dependency profile. A PS4-only Gen4 build can be configured from a developer shell with a C++23 compiler and Ninja:

```sh
python source/gen4/tools/prepare_dependencies.py --platform windows
cmake -S source/gen4 -B build/windows-gen4 -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DLUMEN_GEN4_FFMPEG_PREBUILT_DIR=C:/absolute/path/ffmpeg-windows-x64
cmake --build build/windows-gen4 --target lumen_gen4_runtime --parallel 4
```

The example uses POSIX line continuation; in PowerShell put the configure command on one line. Supply a Windows FFmpeg package compatible with the selected compiler and the archive layout above. No fresh Windows build is certified by this snapshot. Linux has no dedicated profile in the Gen4 dependency preparer, and the active Gen4 ARM64 implementation accepts only macOS and Android. The presence of inherited Linux/Windows scripts does not establish a complete supported PS5 build or equivalent platform compatibility.

## Validation and limitations

The initial export recorded CMake parsing, the native Metal build graph, source-manifest paths and dependency-bootstrap checks. [SOURCE_SNAPSHOT.json](SOURCE_SNAPSHOT.json) records the current export and its verification scope. The [changelog](CHANGELOG.md) distinguishes the separate Android package and iOS development checks.

[CONTENTS.sha256](CONTENTS.sha256) records exported file bytes. Check it with `sha256sum -c CONTENTS.sha256` where available, or `shasum -a 256 -c CONTENTS.sha256` on macOS. This is an integrity check, not a build test; line-ending conversion or local edits can change hashes. The separately downloaded sources are checked by the dependency bootstrap.

## Licences and provenance

Read [LICENSE](LICENSE), [LICENSES.md](LICENSES.md) and [NOTICE](NOTICE), along with the per-file notices and dependency records. Original Lumen integration is GPL-2.0-only unless a file says otherwise. This does not replace inherited MIT, GPL-2.0-or-later or other component terms.

Anyone may request the complete corresponding source for the iOS build 6 IPA from GS-Soft, including the iOS dashboard, build recipes and relinking materials. The written offer includes contact details and terms. [Build 6 source offer](https://github.com/gs-soft-it/lumen-emu/releases/download/v0.1.0-ios-build6/SOURCE-OFFER.txt)
