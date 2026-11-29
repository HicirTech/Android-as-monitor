# Android USB Monitor

Spike: an Android phone or tablet without root, or [a web browser](#in-a-browser) on any screen, becomes a Windows display at its panel's own resolution, size and refresh rate, with picture and sound in one low-latency stream. The screen starts it: open the app or the page, and the PC plugs the monitor in. Leave it, and the PC unplugs it. Nothing in that needs adb or developer options.

| Part | Runs on | Role |
| --- | --- | --- |
| `android/` | Android 13+, or Android 11 on [the TV](#on-a-tv) | Finds the PC, reports the panel, decodes and shows frames 1:1, plays sound |
| `browser/` | A Chromium browser, on an HTTPS page | The same client as a web page, decoding with WebCodecs |
| `companion/` | Windows 11, unelevated | `aum-agent.exe` waits for screens in the notification area; `aum-companion.exe` builds the EDID, captures, encodes and streams, one process per session |
| `driver/` | Windows 11, UMDF | Virtual display (IddCx) that offers exactly one mode, the one in the EDID |

## Set up

The APK build needs a JDK 17 or newer and the Android SDK with platform 36, through `JAVA_HOME` and `ANDROID_HOME`.

```powershell
tools\get-toolchain.ps1     # private MSVC, SDK and WDK in %LOCALAPPDATA%\usb-monitor-toolchain
tools\build-driver.ps1
tools\build-companion.ps1
tools\build-apk.ps1
```

Then, from an elevated PowerShell, with `aum-agent.exe` not running: `tools\install-driver.ps1`. It installs the driver, and lets screens through Windows Firewall on the two ports the PC listens on. `tools\uninstall-driver.ps1` removes everything it added. Rerun the install after each driver rebuild.

Install `android\app\build\outputs\apk\release\app-release.apk` on the device like any other APK file.

## Use

Start `out\companion\aum-agent.exe`. It sits in the notification area and listens; while no screen is connected it holds no GPU. Tick "Start with Windows" in its menu to have it there after every sign-in.

Open the app on the device, on the same network as the PC. It finds the PC by itself. The first time it shows a pairing code: choose "Add a screen" in the tray menu and type it. From then on, opening the app is all it takes.

- Set the phone to its highest refresh rate, or Android only offers 60 Hz. Tap "Got it" if Android explains full screen the first time.
- One screen is the monitor at a time. A second one says which screen has it, and a tap moves the monitor there.
- The tray menu stops the monitor, pauses the PC so that no screen can take it, and forgets a paired screen.
- Session logs and `agent.log` are in `%USERPROFILE%\.android-usb-monitor`, with `screens.txt`, the list of paired screens.

The monitor renders and encodes on the NVIDIA GPU when there is one, through NVENC; any other GPU uses Media Foundation. Windows sees the monitor at twice the panel's refresh rate, and the screen gets one frame per panel period: composing an indirect display at the panel's own rate, Windows loses frames in bursts. Options given to `aum-agent.exe` reach every session, `--render-adapter NAME`, `--bitrate-mbps N` or `--compose-multiple 1` for instance.

`aum-companion.exe` does the same from a console:

| Command | Purpose |
| --- | --- |
| `serve` | What `aum-agent.exe` does, printing what happens; Ctrl+C stops it |
| `pair --code CODE` | Lets the screen that shows this code in, like "Add a screen" |
| `screens` | Lists the paired screens; `--forget NAME` removes one |
| `run` | One session in the foreground for [measuring](#measure) |
| `encoder-bench` | Measures capture to bitstream with no screen; `--pattern scroll` is the worst case, `--pattern wander` gives frames of many sizes, `--peak-mbps` and `--largest-frame-kbit` give the encoder the rates a slower link would, `--dump` saves the bitstream |
| `inspect-displays` | Shows what Windows reports for every display, and the playback endpoints |

`tools\driver-events.ps1` prints the driver's messages from the Application event log.

### The link

A screen reaches the PC over any network both are on: Wi-Fi, a wired adapter, or the phone's USB tethering, which makes the cable a network. It asks its networks for PCs on UDP port 27183, then dials TCP port 27183 on the one that answers.

- Before any picture crosses the link, both ends prove that they hold the screen's pairing code, each with an HMAC over the other's random bytes, so the code itself is never sent. Each screen has its own code, which is how one screen can be forgotten without the others.
- Nothing encrypts the link yet: the picture and the sound cross the network in the clear. Use it only on a network you trust.
- The firewall rules open those two ports on private networks. On a network Windows calls public they open the screens' port only over a cable and only to that network's own addresses, which is what USB tethering needs.
- Over Wi-Fi the app holds a low-latency lock while a link is up, because Wi-Fi power save collapses the stream for seconds otherwise.
- The stream is its own link test, over a cable as over a network. It starts at an eighth of its bitrate, the screen says when each frame arrived, and the PC keeps the bitrate where a usual frame passes in a little over half a frame period and the largest frame in one, so that sound never waits long behind a frame. The bitrate is also no more than fits into that largest frame a little over twice: with less room NVENC stops keeping to the bitrate it is given, and sends up to half as much again, or frames too large to pass in time. `--bitrate-mbps N` is the most the picture gets, 100 unless given, and a link too fast to measure gets all of it. `--follow-link off` gives every link the full rate.
- What a link carries is read from how much longer larger frames take than smaller ones, as the middle of the last ten seconds: one frame, or two seconds of them, says little over Wi-Fi. A link that lets nothing through for a moment and then delivers what waited is not asked for less. One whose frames arrive further apart than they were sent carries less than is sent, and is asked for less at once. While such a moment is remembered the stream keeps to its share of what the link carried then, and a link that has another one soon after is remembered for twice as long, up to a few minutes: Wi-Fi, which has them every few seconds, ends up at a rate it carries even then.

Measured over Wi-Fi with the build before this one, when the PC still dialled the phone: on a 6 GHz Wi-Fi 7 network, 5 minutes on an idle PC showed no gap over 50 ms between frames, and with a game running a freeze of under a second came about every 4 minutes. USB tethering has not been measured.

### On a TV

One TV works so far: a TCL C745 (`Build.PRODUCT` `G05_4K_GB`) on Android 11, at 3840x2160 and 119 Hz. Keep the TV awake, because its screensaver keeps the app from getting focus. It was measured before screens dialled the PC, and has not been run again since.

- Android reports only the TV's 1080p layout, so `TvPanel` holds the real panel. Another TV needs its own entry there.
- SurfaceFlinger stays at 60 Hz, so the picture uses tunneled playback, straight to the video plane.
- The decoder firmware halves a 4K stream above 60 fps. It reads the rate from the SPS and also measures it from the timestamps, so the app declares 60 fps in both. In low latency mode the firmware shows frames as they arrive, whatever they say.
- The decoder path tops out near 1000 Mpixel/s, which is 119.7 fps at the 3840x2176 NVENC codes for 2160 lines. At 120 fps its queue grows by about 2 ms each second, so the app asks for 119 Hz.

From capture to the decoder's report that a frame was rendered, the median is about 18 ms, once the queue left by the start has drained after about 10 seconds.

- Full-screen motion (`--pattern scroll`) reaches about 113 fps, and latency climbs past 180 ms.
- The decoder holds the newest 2 frames until newer ones arrive, so the last change on a desktop that goes still can stay hidden until the next one.
- What reaches the panel has not been measured, only what the decoder reports.

### In a browser

A screen with a recent Chromium browser can be the monitor, a car's centre screen for one. The monitor is the page: its size in device pixels, rounded down to even numbers for the encoder, at the refresh rate the page measures. A browser cannot tell how big its screen is, so the page takes the whole screen's diagonal in inches as `?diagonal=`, 15.4 if it is left out.

`aum-agent.exe` serves the page itself, on port 27190, from the `browser` folder next to `out`. `--web off` turns that off.

- Browsers decode video only on HTTPS pages, so the port needs a reverse proxy with a real certificate in front of it, with WebSockets on. Some browsers, car browsers among them, refuse private addresses even behind a name, so that name may have to point at a public address that the router loops back.
- A page is let in when the device its browser runs on has its hardware (MAC) address in `%USERPROFILE%\.android-usb-monitor\browser-allow.txt`, one per line, written `00-00-5E-00-53-01`, `00:00:5e:00:53:01` or `00005E005301`, with anything after it on the line as a note. The agent makes the file with nothing in it but comments, and reads it again at every try. A refused page says why, and names the hardware address of its device.
- A line `proxy <IP address>` names the reverse proxy, and only a proxy listed so is believed when its `X-Real-IP` header says which device a browser is on. It has to pass the browser's `Host` header on unchanged, since the PC takes a WebSocket only from a page it served itself.
- A hardware address is visible only on the PC's own network, so a page from the internet or from behind another router is never let in, and a browser on the PC itself only on `localhost`. The address is no secret, though: whoever on that network takes a listed address is let in.
- A decoder that falls more than about 150 ms behind, as after a link that stalled, drops what it holds and starts again from a keyframe the page asks the PC for, and a page that is not being drawn decodes nothing. So the picture is never left behind, at the price of a visible restart.
- Tap the screen for its statistics and an Exit button, which ends the stream and so unplugs the monitor. The page also sends its statistics to the PC every 2 seconds, and the session's log keeps them.
- "Sound delay test", next to Exit, shows a flash and plays a click once a second, with buttons that hold the flash back until the two come together: that is how far the screen's own sound path is behind its picture.
- "Picture waits for sound" holds the picture back by that much and by what the sound waits in the page, so that both come together. It gives up latency, about a quarter of a second in the car this client was written for, so it is off whenever the page starts and only this switch turns it on: for a film, say, where a late picture does not matter. The browser remembers the test's result, so the test is run once per screen.

In a car's browser over 5 GHz Wi-Fi, at 1922x1080 and 60 Hz, capture to the vsync a frame is drawn on took 15 ms at the median and 23 ms at p95. The phase between the PC and the screen slides, so about a fifth of the frames wait one vsync, and 2.4% were skipped, mostly in bursts. That was measured through the separate relay that the agent has since replaced.

Sound waits in the page only as long as it has to: the page measures how late packets come and how much the browser takes in one go, and keeps a few milliseconds beyond that. In Edge on the PC itself that is 10 to 18 ms. That car's browser takes sound 43 ms at a time, sometimes twice that, so there it is 90 to 125 ms, and behind the page the car's audio path adds about 130 ms by the sound delay test, where the browser reports 184 to 224 ms. The page cannot shorten that part: in that car sound stays about 0.2 s behind the picture unless the picture waits for it.

Over that car's Wi-Fi a frame takes about 3 ms and its bytes at about 170 Mbps. Every ten seconds or so the link carries less than is sent for a quarter of a second, a scene change after a quiet picture being enough, and the stream answers with less for a second or two. Several times in ten minutes nothing comes through for a fifth of a second, which is longer than sound waits in the page, so the sound is then heard to stop for a moment. That car's browser also stops the whole page now and then, once for six seconds: the sound that piled up meanwhile is skipped in one go, and what follows plays as it comes.

### Measure

`run` is one session in the foreground, with what a test needs. It listens on the same ports, so quit the agent first.

```powershell
out\companion\aum-companion.exe run --source pattern --seconds 30 --audio-endpoint tone   # whole pipeline, no driver needed
out\companion\aum-companion.exe run --seconds 30                                          # native mode check and frame rate test
out\companion\aum-companion.exe run --link network --seconds 30                           # the same, to a screen that dials in
```

Without `--link network` it is the one path that uses adb: it starts the app on a phone with USB debugging on, streams through `adb reverse`, and reads SurfaceFlinger's present times. The `on screen` and `capture to on screen` lines and the PASS or FAIL are then what really reached the panel, and `panel` is the rate it really runs at. With more than one device attached, add `--serial <serial>`.

With `--link network` it waits for a paired screen to open its app, and asks the phone nothing through adb, because that stalled the picture over Wi-Fi for seconds at a time. `--phone-checks on` runs the checks anyway, knowing that they can disturb what they measure.

Keep the PC awake and unlocked: with its screen off, Windows gives the virtual monitor no frames and timers run late.

## Structure

```text
android/        App: PcFinder finds the PC, StreamSession dials it and owns the link, LinkAuth proves the pairing code, PanelSpec reads the panel, TvPanel knows the panel a TV hides, VideoDecoder and AudioPlayer play the stream, HevcSpsTiming changes the rate a stream declares, VsyncSlots gives each frame its own vsync
browser/        Web client: client is the flow, wire mirrors the stream protocol, frame-pacer gives each frame its own vsync, playout-queue decides how long sound waits and pcm-player plays it, sync-test compares a screen's sound with its picture, picture-hold lets the picture wait for the sound
companion/      PC programs: agent listens and runs one session at a time, each handed to a process of its own by session_handoff; greeter, screen_list, link_auth and browser_access decide who is let in, discovery answers screens that look for the PC, web_endpoint and websocket serve the page; tray is the agent's menu. run_monitor is a session's flow, edid builds the monitor description, video_pipeline drops frames before encoding, never after, link_rate_control keeps the stream inside what its link carries, nvenc_encoder and mf_encoder encode, gpu_clock_holder keeps NVIDIA out of its idle clocks, phone_cadence reads what reached the panel
driver/         IddCx driver: control_pipe unplugs the monitor when the companion goes away, frame_tap shares desktop frames with the companion
shared/         What both sides must agree on: driver protocol, stream protocol, EDID timing
third_party/    nvEncodeAPI.h at a pinned commit, see SOURCE.txt
tools/          Toolchain, build, driver install and check scripts
```
