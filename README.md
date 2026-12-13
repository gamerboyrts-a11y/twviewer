<div align="center">

<img src="icon.png" alt="TwViewer Icon" width="128" height="128">

# TwViewer 1.0.8

**Twitch viewer for New 3DS / New 2DS XL**

An independent homebrew client for watching Twitch on Nintendo handhelds.

Live video (MVD hardware decode) • AAC audio • IRC chat

</div>

## Install TwViewer 1.0.8

Choose one format for your New Nintendo 3DS, New Nintendo 3DS XL or New Nintendo 2DS XL.

| HOME Menu | Homebrew Launcher |
| --- | --- |
| [Download the CIA](https://github.com/gamerboyrts-a11y/twviewer/releases/download/v1.0.8/twviewer.cia) | [Download the 3DSX](https://github.com/gamerboyrts-a11y/twviewer/releases/download/v1.0.8/twviewer.3dsx) |
| <img src="https://github.com/gamerboyrts-a11y/twviewer/releases/download/v1.0.8/twviewer-cia-qr.png" width="228" height="228" alt="FBI QR code for TwViewer 1.0.8 CIA"> | <img src="https://github.com/gamerboyrts-a11y/twviewer/releases/download/v1.0.8/twviewer-3dsx-qr.png" width="228" height="228" alt="Download QR code for TwViewer 1.0.8 3DSX"> |
| In FBI, choose **Remote Install → Scan QR Code**. The CIA updates the existing TwViewer installation. | Scan with your phone or use the download link. Copy `twviewer.3dsx` to `sd:/3ds/` and open it in Homebrew Launcher. |

For sound, run the DSP1 homebrew once to install the console's DSP firmware.

## Watch a stream

1. Open **Channels** with **Y**, then press **X** to enter a channel name. Press **A** to reopen a channel from your history.
2. Choose a video quality in **Settings**. Start with **360p**. Both 360p modes automatically display up to 30 frames per second.
3. Use **L** and **R** to change tabs. Press **SELECT** to show or hide the stream title, game and viewer count. Press **START** to exit.

You can watch and read chat as a guest. To send messages or browse **Discover**, tap **Login** in Settings. Open [twitch.tv/activate](https://www.twitch.tv/activate) on your phone or PC and enter the code shown on the top screen.

| Video | Discover |
| --- | --- |
| ![Video](screenshot/topscreen.png) | ![Discover](screenshot/DiscoverTab.png) |

## Playback and sound

| Quality | When to use it |
| --- | --- |
| **360p** | Default for most channels. |
| **360p Ad-Free** | Waits for live video during recognized ad breaks. Results vary by stream. |
| **160p** | Uses less bandwidth if playback keeps buffering. |
| **160p Compatibility** | Uses software decoding for channels with a gray or distorted picture, including Amazon Music. |

Changing quality restarts video and keeps chat connected. Compatibility lasts for the current session. The next launch uses your last saved quality. After sleep or a visit to HOME, playback reconnects to the live stream.

Under **Settings**, use **Audio Compressor** to reduce volume differences or tap **Volume Boost** to cycle through 100%, 200% and 300%.

If video pauses, give the player a moment to refill its buffer. If a stream stays unavailable, rejoin it from **Channels**. Check the status above the chat input if messages stop. Chat reconnects automatically after a connection error. If login fails, sign in again from Settings.

## Saved files

TwViewer stores settings in `sd:/config/twitch_settings.txt` and recent channels in `sd:/config/twitch_channels.txt`. Keep `sd:/config/twitch_token.txt` private. It contains your Twitch login.

See the [build guide](cia-build/README.md) to compile from source.

## Credits

TwViewer uses these tools and libraries.

- **[devkitPro](https://devkitpro.org/)** — devkitARM toolchain for 3DS homebrew
- **[libctru](https://github.com/devkitPro/libctru)** — Nintendo 3DS userland library
- **[citro2d](https://github.com/devkitPro/citro2d) / [citro3d](https://github.com/devkitPro/citro3d)** — GPU rendering libraries
- **[FFmpeg](https://github.com/Core-2-Extreme/Video_player_for_3DS)** — prebuilt 3DS static libs from Core-2-Extreme's Video_player_for_3DS
- **[mbedTLS](https://github.com/Mbed-TLS/mbedtls)** — TLS/SSL library for IRC
- **[curl](https://curl.se/)** — HTTP client and TLS connection setup for IRC
- **[stb_image](https://github.com/nothings/stb)** — single-header image loading library

## License

MIT License - free to use, modify, and distribute.

**Third-party components**
- FFmpeg libraries: LGPL 2.1+ (prebuilt by [Core-2-Extreme](https://github.com/Core-2-Extreme/Video_player_for_3DS))
- mbedTLS: Apache License 2.0
- curl: MIT-style license
- stb_image: Public domain / MIT
- libctru, citro2d/3d: zlib License

## Disclaimer

This homebrew application is provided as-is. Use it at your own risk.

TwViewer is an independent project and is not affiliated with, endorsed by, or sponsored by Twitch Interactive, Inc. "Twitch" is a trademark of Twitch Interactive, Inc.
