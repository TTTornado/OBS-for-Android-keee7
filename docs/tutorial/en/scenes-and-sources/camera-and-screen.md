# Camera & Screen Capture

This guide covers the three core built-in capture inputs on Android: **Screen Capture (MediaProjection)**, **Built-in Camera (Camera2)**, and **Nikon Webcam (Z Series)**.

## 1. Screen Capture (MediaProjection)

Ideal for mobile gaming streams and app demos, with built-in internal system audio capture.

![Android 14+ Single-App Screen Sharing Consent](../../images/fig11-screen-consent.webp)

* **Single App vs. Entire Screen**: On Android 14 and later, the system consent prompt lets you choose **Share one app** or **Share entire screen**. Sharing a single app keeps your launcher, notifications, and private messages hidden when switching apps, and OBS automatically adapts to orientation or window-size changes.
* **Capture Resolution & Fill Mode**: Keeping **`1080p cap (keep aspect, reduce memory bandwidth)`** is recommended; custom VirtualDisplay resolution, auto-crop black bars (rotation without restarting), and center-crop fill are also supported.
* **Capture Frame Rate & Live Negotiated FPS**: Supports `Auto (follow display & canvas)` and `Custom frame rate`. In Auto mode, Properties displays the live negotiated rate (e.g., `Auto (60 fps · display 120 Hz / canvas 60 fps)`).
* **Show Touch Cursor (System Show Taps)**: Displays global touch dots during tutorials or gameplay captures using Android's native **Show taps** layer:
  * Tap **Open "Show taps" in Developer Options** inside Properties to toggle it manually;
  * When `WRITE_SECURE_SETTINGS` is granted via ADB or Shizuku, OBS automatically enables Show taps when capture starts and restores the original state on stop.
* **GPU Screen Capture (Experimental)**: Enabled by default for zero-copy `SurfaceTexture` / OES rendering. Only uncheck to fall back to CPU capture if a specific device exhibits visual corruption or black frames.
* **Alpha / Transparency Handling**: Keep **Compatible (Default)** for normal displays; choose **Preserve Alpha (Straight)** or **Preserve Alpha (Premultiplied)** if capturing transparent floating widgets or overlays.
* **System Audio**: MediaProjection attaches internal system audio automatically, displaying live sample rate and peak meters at the bottom of the source properties.

## 2. Built-in Camera (Camera2)

![Built-in Camera Camera2 Properties](../../images/fig14-prop-camera.webp)

* **Camera, Optical Lens Labels & Facing Preference**: Leave **Camera** on `Auto` and select **Front** or **Back** under **Facing Preference**. When picking a lens manually, the dropdown displays optical labels (**Ultra-Wide / Wide / Standard / Telephoto**), focal length (`mm`), and logical multi-camera indicators.
* **Live Zoom Ratio**: Adjust **Zoom Ratio** in real time without interrupting capture; logical multi-camera phones automatically switch between ultra-wide, main, and telephoto lenses.
* **One-Tap Flip Camera**: Whenever a Built-in Camera source sits in the active top-level scene, Controls reveals a **Flip Camera** shortcut button to toggle front/rear lenses instantly.
* **GPU Zero-Copy Passthrough & 60+ fps High-Speed Sessions**: **GPU Zero-Copy Passthrough** is enabled by default to deliver camera frames directly to the GPU with minimal CPU load and latency (automatically falling back to CPU conversion when color overrides, deinterlacing, or async filters are active).
* **Resolution & Canvas-Matched FPS**: `Auto` chooses the largest resolution up to `1920×1080` and matches the closest FPS range to your OBS canvas rate—automatically engaging Android **High-Speed Sessions** for 60+ fps canvases in GPU mode—and displays the resolved size/FPS live in Properties. In low light, drop manually to `1280×720` or fixed `30 fps`.
* **Rotation & Color Matrix**: Correct orientation using **Rotation** (90°/180°/270°), or switch between `Rec. 709` and `Rec. 601` if skin tones look shifted.
* **Background Policy**: Android requires apps to release camera hardware when backgrounded. OBS pauses the camera session automatically and resumes cleanly when you return to the foreground.

## 3. Nikon Webcam (Z Series Direct USB)

With a Nikon Z-series mirrorless camera, a single USB cable brings live view directly into OBS without an HDMI capture card:

1. Set the camera's USB mode to **MTP/PTP** and connect it to your phone or tablet.
2. Add **Nikon Webcam (Z Series)**, tap **Request USB Permission**, and confirm the Android USB prompt.
3. **Live View Resolution** supports `QVGA 320×240`, `VGA 640×480`, and `XGA 1024×768 (default cap)`, with **JPEG Quality (0–5)** to balance sharpness and USB bandwidth.
4. If OBS warns that the camera refused Live View, make sure the camera is not in menus/playback, has sufficient battery, is not overheating, and is not recording internally.
