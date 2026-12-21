<!-- Links -->

[releases]: https://github.com/tuzer69/VOT/releases/latest
[issues]: https://github.com/tuzer69/VOT/issues
[vot-ext]: https://github.com/ilyhalight/voice-over-translation
[vot-js]: https://github.com/FOSWLY/vot.js
[ffmpeg]: https://ffmpeg.org/download.html
[cloudflared]: https://github.com/cloudflare/cloudflared/releases/latest
[badge-ru]: https://img.shields.io/badge/%D1%8F%D0%B7%D1%8B%D0%BA-%D0%A0%D1%83%D1%81%D1%81%D0%BA%D0%B8%D0%B9-white
[badge-en]: https://img.shields.io/badge/lang-English-white

<div align="center">
  <img src="docs/logo.png" width="96" alt="VOT">
  <h1>VOT</h1>
  <p><b>Yandex voice-over translation for the video files on your disk</b></p>

[![ru][badge-ru]](README.md)
[![en][badge-en]](README-EN.md)

[![Release](https://img.shields.io/github/v/release/tuzer69/VOT)][releases]
[![Build](https://github.com/tuzer69/VOT/actions/workflows/build.yml/badge.svg)](https://github.com/tuzer69/VOT/actions/workflows/build.yml)
[![License](https://img.shields.io/github/license/tuzer69/VOT)](LICENSE)
![Windows 10/11 x64](https://img.shields.io/badge/Windows-10%20%2F%2011%20x64-0078D4)
![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C)

[Download][releases] ·
[Quick start](#quick-start) ·
[Features](#features) ·
[FAQ](#faq) ·
[Building](#building-from-source)

  <img src="docs/screenshot-dark.png" alt="VOT main window: the queue and per-video details" width="860">
</div>

---

VOT takes a video file or a whole folder and adds a translated voice-over audio track to every video. Translation and voicing are done by the Yandex service — the one behind Yandex Browser and the [voice-over-translation][vot-ext] extension. Source files are never modified: the result is saved next to them.

> [!NOTE]
> VOT is an independent project. It is not affiliated with Yandex and is not an official Yandex product. All rights to the translation service belong to their respective owners.

## Features

- 🎬 **A file or a folder.** Subfolders are processed too, and the folder structure is kept in the output.
- 🗣️ **Two kinds of voice-over.** Live Voice with natural voices (needs a Yandex sign-in) and Standard (no sign-in).
- 🌍 **Translation into Russian, English and Kazakh** — the languages the service can voice.
- 🔎 **The source language is detected automatically** from the audio track tag. An untagged track is recognized by the service, and a track already in the target language is left as is.
- 🎞️ **Long videos and multiple tracks.** A video is cut at pauses and translated in parts; every foreign track gets its own translation.
- ⏯️ **A queue you control.** Up to 12 videos and parts at once, with pause, resume and stop.
- 👥 **Several Yandex accounts**, automatic sign-in renewal and a backup account.
- ♻️ **Nothing is done twice.** Finished voice-over is cached, finished videos are verified by checksum.
- 🧾 **Per-video history** and a diagnostic log that never contains tokens or links.
- 🌐 **Interface in 20 languages**, light and dark themes.
- 🧳 **Portable.** No installer, no registry; everything lives next to the app.

<div align="center">
  <img src="docs/screenshot-main.png" alt="Light theme, Russian interface" width="49%">
  <img src="docs/screenshot-settings.png" alt="Settings window" width="38%">
</div>

## Quick start

1. Download the archive from **[Releases][releases]** and unpack it into any folder you can write to.
2. Run `VOT.exe`, choose a video or a folder and press **Start**.

Nothing else to install: FFmpeg and cloudflared are already in the archive.

The unpacked folder:

```
VOT\
├─ VOT.exe           window
├─ vot-cli.exe       console runner
├─ vot-engine.dll    translation engine
├─ bin\              ffmpeg.exe, ffprobe.exe, cloudflared.exe
└─ state\            created automatically: settings, accounts, cache, log
```

For Live Voice press **Sign in…**: a Yandex page opens; after signing in, type the code it shows into the app. Standard needs no sign-in.

## How it works

```mermaid
flowchart LR
    A[Video on disk] --> B[FFprobe:<br>tracks and languages]
    B --> C[FFmpeg:<br>track audio]
    C --> D[cloudflared:<br>temporary link]
    D --> E[Yandex service:<br>translation and voicing]
    E --> F[FFmpeg:<br>new track in the video]
    F --> G[Verification<br>and publishing]
```

1. FFprobe reads the tracks; the app computes the checksum of the source.
2. For every foreign track FFmpeg makes a small helper clip with its audio.
3. The Yandex service fetches material by URL, so the clip is published through a temporary cloudflared tunnel while it is being translated. The link works only while that part is in progress.
4. The engine sends the translation request and waits for the voice-over, honouring the pauses the service asks for.
5. FFmpeg adds the voice-over to the original video as a new track. Video and existing tracks are copied without re-encoding.
6. The result is verified and only then appears in the output folder under the source file name.

Only audio leaves your computer. The video itself is never uploaded or modified.

## Usage

### Window

- Choose the source with “File…” and “Folder…” or drop it onto the window.
- By default the result goes to a `VOT` folder inside the source. Another folder can be chosen in “Output”.
- Selecting a row in the queue opens “Details” on the right: the state of the file and its whole processing history. “Clear” erases the history of the selected video.
- Running again on the same folder redoes nothing: finished files get the “Verified” state.

There is one output folder for all modes. If it already holds a translation of the same video with another voice-over or into another language, the app does not overwrite it and asks you to choose another folder.

### Console

```bat
vot-cli "D:\Courses" --voice standard --jobs 4
vot-cli "D:\Video\lesson.mp4" --to en -o "D:\Translated"
```

| Option | Meaning |
| --- | --- |
| `--output`, `-o` | Output folder. Default: `VOT` inside the source |
| `--voice standard` | Standard voice-over. Default: Live Voice |
| `--to ru\|en\|kk` | Target language. Default: `ru` |
| `--lang auto\|code` | Language of untagged tracks. Default: `auto` |
| `--jobs 1…12` | How many videos and parts to process at once. Default: 4 |
| `--limit N` | Process only the first N files |
| `--proxy URL` | SOCKS5 for control requests |
| `--account ID` | Yandex account, if there are several |

Accounts: `vot-cli login`, `vot-cli login --check`, `vot-cli accounts`, `vot-cli logout ID`.

Exit codes: `0` — done, `1` — error or sign-in needed, `2` — bad invocation, `130` — stopped.

Console messages are in Russian.

### Settings

The gear button in the window header.

| Setting | What it does |
| --- | --- |
| Check for updates and its interval | Once a day, 3 days, 7 days or a month the app asks GitHub for the latest release. If a newer version exists, it tells you and opens its page. It never downloads or installs anything itself |
| Voice-over cache and its folder | Keep finished voice-over. The cache size is shown; “Clear cache” removes voice-over files only |
| Diagnostic log and its folder | A detailed record of the work for troubleshooting |
| Connection | Direct or through your own SOCKS5, with a check |

## Where things are stored

The app keeps everything of its own in the `state` folder next to itself.

| Path | Contents |
| --- | --- |
| `state\settings.json` | Window settings |
| `state\accounts\` | Yandex sign-ins, encrypted with Windows DPAPI for the current user |
| `state\proxy.secret` | Your proxy address, encrypted the same way |
| `state\cache\` | Voice-over cache |
| `state\logs\` | Diagnostic log |
| `state\receipts\`, `state\reports\` | Receipts for finished files and batch reports |
| `state\history.json` | Processing history of videos |

> [!WARNING]
> Never publish or share the `state` folder: it holds your Yandex sign-ins.

## FAQ

<details>
<summary><b>Why is cloudflared needed?</b></summary>

The Yandex service translates only what it can download by URL, while your files are on disk. For the duration of the translation cloudflared opens a temporary link to a helper clip with the track audio. No Cloudflare account is required. Once the part is translated, the link stops working.
</details>

<details>
<summary><b>Do I need a Yandex account?</b></summary>

For Live Voice — yes. Standard voice-over needs no sign-in.
</details>

<details>
<summary><b>Where is my sign-in stored and how safe is it?</b></summary>

In `state\accounts` next to the app. The records are encrypted by Windows (DPAPI) for your user account: they cannot be opened on another computer or by another user. Tokens and links are never written to the diagnostic log.
</details>

<details>
<summary><b>A video is not translated, or translation takes long</b></summary>

Translation is done by the Yandex service, and the app can do no more than the service can. The service may refuse a particular video, limit the request rate or take a long time on a long recording. The app honours the pauses it sets, including after a restart. The reason for a failed file is shown in the “Details” column and panel.
</details>

<details>
<summary><b>Can I use a proxy?</b></summary>

Yes: Settings → Connection → “Own SOCKS5 proxy”. Sign-in and control requests go through it; finished voice-over is downloaded directly.
</details>

<details>
<summary><b>Does the app update itself?</b></summary>

No. It only tells you that a new version is out and opens the release page. Download and replace the files manually; keep the `state` folder where it is.
</details>

## Building from source

You need CMake 3.20 or newer and a C++20 compiler. During configuration CMake downloads the libcurl 8.17.0 sources and verifies them by SHA-256, so network access is required.

**MinGW-w64 from [MSYS2](https://www.msys2.org)** — this is how releases are built:

```sh
pacman -S mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DVOT_REPOSITORY=tuzer69/VOT
cmake --build build
```

**Visual Studio 2022, x64:**

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DVOT_REPOSITORY=tuzer69/VOT
cmake --build build --config Release
```

The build produces `VOT.exe`, `vot-cli.exe`, `vot-engine.dll`, plus `vot-tests.exe` and `fake-cloudflared.exe` for the tests.

The built app needs FFmpeg, FFprobe and cloudflared. A script downloads them — the same versions that go into the release, verified by SHA-256:

```sh
bash scripts/fetch-tools.sh bin
```

Put the resulting `bin` folder next to the app or set the `VOT_BIN` environment variable to it. Other builds work too: [FFmpeg][ffmpeg] for Windows x64 and [cloudflared][cloudflared] (`cloudflared-windows-amd64.exe`, renamed to `cloudflared.exe`).

| CMake option | Purpose |
| --- | --- |
| `VOT_REPOSITORY` | GitHub repository (`owner/name`) whose releases the app checks for a new version. Empty — nothing to check |
| `BUILD_TESTING=OFF` | Do not build the tests |

### Tests

Testing an existing build requires Python 3.8 or later. Run this from the project root.

```bat
python scripts/run_tests.py --no-build --config Release --bin "C:\path\to\bin"
```

The runner starts local HTTP and SOCKS5 servers. The translation service, Yandex ID, GitHub and cloudflared are replaced with fakes, while FFmpeg is the real one. See [CONTRIBUTING.md](CONTRIBUTING.md#собрать-и-проверить) for build and filter options.

### Releasing a new version

1. Bump the version in `CMakeLists.txt` (`project(VOT VERSION x.y.z …)`) and in the file version info in `src/desktop/app.rc`, and add an entry to `CHANGELOG.md`.
2. Create the tag `vx.y.z` and push it to GitHub.
3. The `release` workflow builds the app, runs the tests and attaches a ready-to-run archive to the release.

The FFmpeg and cloudflared versions for the archive are pinned in `scripts/fetch-tools.sh`. To update them, change the version number and the SHA-256 there.

Installed copies will see the release at their next update check: the tag is compared with the build version number by number.

## Source layout

| Directory | Responsibility |
| --- | --- |
| `src/core` | Errors, cancellation, paths, SHA-256, JSON on disk. `platform.hpp` is the only boundary with the operating system |
| `src/media` | FFprobe and FFmpeg: track parsing, cutting at pauses, joining, muxing and verifying the result |
| `src/results` | File layout of the app, receipts, unfinished publications, reports |
| `src/jobs` | A batch with start, pause, resume and stop commands; settings; the log |
| `src/accounts` | Yandex ID accounts: sign-in, storage, expiry, renewal |
| `src/provider` | The service protocol and the translation engine — a separate `vot-engine` module with a C interface (`vot_engine.h`) |
| `src/network` | Control HTTPS requests on libcurl, a local audio relay for the tunnel |
| `src/updates` | The check for a new version on GitHub |
| `src/i18n`, `src/desktop/lang` | Interface translations: one file per language; the Russian text in the code is the key |
| `src/desktop`, `src/cli` | The Win32 window and the console runner. Both only send commands to the batch and show its events |
| `tests` | Tests with real FFmpeg and fakes of the network services |
| `third_party` | [JSON for Modern C++](https://github.com/nlohmann/json) 3.12.0 |

Code comments are in Russian. See [CONTRIBUTING.md](CONTRIBUTING.md) for how to propose a change and [CHANGELOG.md](CHANGELOG.md) for the version history.

## Known limitations

- Windows 10 and 11, x64 only.
- The app does not recognize the language of an untagged track itself: the service does. If such a track is already in the target language, this cannot be seen in advance.
- Live Voice into English and Kazakh depends on the service: if it returns a standard voice, the file gets an error advising you to choose Standard.
- Interface translations other than Russian are machine-made. Arabic, Urdu and Persian text runs right to left, but the window layout is not mirrored.
- When Yandex changes the protocol, the engine has to be fixed by hand and a new version released.

## Acknowledgements

VOT does not invent its own protocol; it follows what the authors of two open projects have built. If the app is useful to you, please support them.

| Project | What it is | What VOT takes from it |
| --- | --- | --- |
| [ilyhalight/voice-over-translation][vot-ext] | An extension and userscript that bring Yandex voice-over translation to video sites | The idea and the way of working with the service. VOT does the same for files on disk |
| [FOSWLY/vot.js][vot-js] | The `@vot.js/core` library the extension runs on | The service protocol. The VOT engine is written in C++ and checked against `@vot.js/core` 3.2.5 using recordings of real exchanges (`tests/fixtures/vot`) |

Thanks to the developers of Yandex Browser and Yandex Translate for the service itself.

### Third-party components

| Component | License | How it is used |
| --- | --- | --- |
| [vot.js][vot-js] | MIT | Source of the service protocol |
| [libcurl](https://curl.se/libcurl/) | curl | Network requests, built together with the app |
| [JSON for Modern C++](https://github.com/nlohmann/json) | MIT | JSON parsing, lives in `third_party` |
| [FFmpeg](https://ffmpeg.org) | GPLv3 ([gyan.dev](https://www.gyan.dev/ffmpeg/builds/) “essentials” build) | Separate programs in `bin`, shipped unmodified in the release archive |
| [cloudflared](https://github.com/cloudflare/cloudflared) | Apache 2.0 | A separate program in `bin`, shipped unmodified in the release archive |

License texts are in the [`licenses`](licenses) folder. The exact FFmpeg and cloudflared versions and links to their sources are listed in `bin\README.txt` inside the archive.

## License

[MIT](LICENSE) © tuzer69
