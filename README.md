# Big Screen

Ad-free capture-card viewer for the **Pico Neo 3**: plug an HDMI capture card (UVC) into the headset
and play a Switch, Xbox or anything else on a huge flat or curved screen in VR.

## How it works
- **Video:** Android can't use capture cards as cameras, so the app has its own USB video driver:
  `libusb` (with the USB file descriptor Android gives us) + `libuvc`. It streams uncompressed YUY2
  (1080p60 when the link allows), uploads each frame to the GPU and converts BT.709 YUV to RGB in a shader.
- **Display:** an OpenXR app (no 2D window). The video is drawn into a swapchain that the Pico compositor shows
  as a **quad layer** (flat) or **cylinder layer** (curved). Compositor layers are the sharpest,
  lowest-latency way to put video in a headset.
- **Audio:** the card's HDMI audio appears as a USB microphone; it's piped to the headset speakers
  with low-latency `AudioRecord` → `AudioTrack`.

## Controls
| Control | Action |
|---|---|
| Grip (either hand) | Grab the screen and move it with your hand |
| Right stick up/down | Push the screen away / pull it closer |
| Right stick left/right | Make the screen smaller / bigger |
| Left stick up/down | More / less curve (down to flat) |
| A or X | Recenter the screen where you're looking (keeps tilt, so it works lying down) |
| B or Y | Menu: shape presets, ambient glow, passthrough, 3D mode, sharpen, scanlines, favourites, info |

Settings and three favourite screen setups are remembered between sessions.

**Ambient glow** spreads the picture's edge colours onto a soft layer behind the screen (like Hyperion/Ambilight).
**3D mode** shows side-by-side or top-bottom 3D sources (e.g. emulators or PC games outputting SBS) with one half per eye.

## Install
Pico: Settings → General → About, tap *Software Version* 7 times, then turn on **Unknown sources** in Developer.
Download `BigScreen.apk` from the [latest release](../../releases/tag/latest) in the Pico browser, open it from Files.
Plug in the capture card, choose **Big Screen** and tick "always" so it opens automatically.

## Build
GitHub Actions builds and publishes the APK on every push to `main` (needs the `KEYSTORE_PASS` repo secret).
`android/app/src/main/cpp/fetch_deps.sh` fetches pinned libusb (LGPL-2.1) and libuvc (BSD).
