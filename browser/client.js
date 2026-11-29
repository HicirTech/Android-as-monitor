// Shows the PC's stream in a browser: the page's canvas is the monitor, at its own device pixels and refresh rate.
// Browsers decode video only on secure pages, so this page has to be reached over HTTPS.
import { DecodeGuard } from "./decode-guard.js";
import { FramePacer } from "./frame-pacer.js";
import { PictureHold } from "./picture-hold.js";
import { runSyncTest } from "./sync-test.js";
import {
  FLAG_KEYFRAME, PacketType, codecFromKeyframe, decodePacket, encodePacket, int64Payload, keyValueText, parseKeyValues,
} from "./wire.js";

const params = new URLSearchParams(location.search);
// A browser cannot tell how big its screen is: the page is told the diagonal of the whole screen in inches.
// 15.4 is the centre screen of the car this client was written for.
const screenDiagonalInches = Number(params.get("diagonal") ?? 15.4);
const displayName = params.get("name") ?? "Web display";
const STATS_INTERVAL_MS = 2000;
const HUD_SECONDS = 6;
const MAX_TRACED_FRAMES = 240;
const REFRESH_SAMPLE_MS = 2000;
// How many of the last drawn frames tell how long a frame takes from leaving the hold to being drawn.
const DRAW_DELAYS_KEPT = 60;
// Set before the page loads again to ask for the monitor that another screen has.
const TAKE_OVER_KEY = "aum-take-over";
// What the sound delay test ended at, and whether the picture waits for the sound: kept by this browser for every later link.
const SOUND_DELAY_KEY = "aum-sound-delay-ms";

const canvas = document.getElementById("screen");
const context = canvas.getContext("2d", { alpha: false, desynchronized: true });
const startButton = document.getElementById("start");
const hud = document.getElementById("hud");
const exitButton = document.getElementById("exit");
const syncButton = document.getElementById("synctest");
const waitButton = document.getElementById("waittoggle");
const syncPanel = document.getElementById("sync");

let socket = null;
let opened = false;
let exiting = false;
let goodbye = null;
let audioContext = null;
let player = null;
let audioStats = null;
// What the sound delay test ended at, once it has been run in this browser.
let soundDelayTestMs = null;
// Whether the picture waits for the sound. That gives up latency, a quarter of a second where the sound's own path is long,
// so it is off whenever the page starts and nothing but its switch turns it on.
let pictureWaits = false;
let decoder = null;
let mimeType = null;
let awaitingKeyframe = true;
let keyframeRequested = false;
let guard = null;
// Frames the decoder has taken and not yet given back as pictures.
let framesInDecoder = 0;
let lastDrawMs = 0;
let framePeriodMs = 0;
let hudUntil = 0;
// Set while a timer waits for the next held frame to fall due.
let releaseTimer = null;
const pacer = new FramePacer();
// Frames wait for their sound before the decoder, not after it: a hardware decoder has only a few pictures to give out.
const hold = new PictureHold();
// How long each of the last drawn frames took from leaving the hold to being drawn.
const drawDelays = [];
const traces = new Map();
const counts = { drawn: 0, late: 0, skipped: 0, dropped: 0 };

const toNs = (ms) => BigInt(Math.round((performance.timeOrigin + ms) * 1e6));
const nowNs = () => toNs(performance.now());

function show(text, seconds = HUD_SECONDS) {
  hud.textContent = text;
  hud.hidden = false;
  hudUntil = performance.now() + seconds * 1000;
}

function send(type, timestamp, payload) {
  if (socket?.readyState === WebSocket.OPEN) {
    socket.send(encodePacket(type, 0, timestamp, payload));
  }
}

// The exact backing size that maps one canvas pixel to one screen pixel.
function devicePixelSize() {
  return new Promise((resolve) => {
    const observer = new ResizeObserver(([entry]) => {
      observer.disconnect();
      const box = entry.devicePixelContentBoxSize?.[0];
      resolve(box ? { width: box.inlineSize, height: box.blockSize }
                  : { width: Math.round(entry.contentRect.width * devicePixelRatio), height: Math.round(entry.contentRect.height * devicePixelRatio) });
    });
    observer.observe(canvas, { box: "device-pixel-content-box" });
  });
}

const middleOf = (values) => [...values].sort((a, b) => a - b)[Math.floor(values.length / 2)];

// The mean frame interval, leaving out the frames the browser missed.
async function measureRefreshHz() {
  const stamps = await new Promise((resolve) => {
    const seen = [];
    const tick = (t) => {
      seen.push(t);
      if (t - seen[0] < REFRESH_SAMPLE_MS) requestAnimationFrame(tick); else resolve(seen);
    };
    requestAnimationFrame(tick);
  });
  const intervals = stamps.slice(1).map((t, i) => t - stamps[i]);
  const median = middleOf(intervals);
  const steady = intervals.filter((interval) => Math.abs(interval - median) < median / 4);
  return 1000 / (steady.reduce((sum, interval) => sum + interval, 0) / steady.length);
}

function physicalSizeMm({ width, height }) {
  const mmPerPixel = (screenDiagonalInches * 25.4) / Math.hypot(screen.width * devicePixelRatio, screen.height * devicePixelRatio);
  return { widthMm: width * mmPerPixel, heightMm: height * mmPerPixel };
}

async function decodesInHardware(codec, { width, height }) {
  try {
    return (await VideoDecoder.isConfigSupported({ codec, codedWidth: width, codedHeight: height, hardwareAcceleration: "prefer-hardware" })).supported;
  } catch {
    return false;
  }
}

function deviceId() {
  try {
    let id = localStorage.getItem("aum-device-id");
    if (!id) {
      id = Array.from(crypto.getRandomValues(new Uint8Array(8)), (b) => b.toString(16).padStart(2, "0")).join("");
      localStorage.setItem("aum-device-id", id);
    }
    return id;
  } catch {
    // Without storage Windows sees a new monitor each time, which only costs it a fresh entry.
    return `${screen.width}x${screen.height}-browser`;
  }
}

async function keepScreenOn() {
  try {
    await navigator.wakeLock?.request("screen");
  } catch {
    // The screen may dim on its own; the stream does not depend on it.
  }
}

function requestKeyframe() {
  if (!keyframeRequested) {
    keyframeRequested = true;
    send(PacketType.KeyframeRequest, 0n);
  }
}

function startDecoder(keyframe) {
  if (decoder && decoder.state !== "closed") decoder.close();
  const codec = codecFromKeyframe(mimeType, keyframe);
  decoder = new VideoDecoder({
    output: onDecoded,
    error: (error) => {
      show(`decoder stopped: ${error.message}; waiting for a keyframe`);
      abandonDecoder();
      requestKeyframe();
    },
  });
  decoder.configure({ codec, optimizeForLatency: true });
  framesInDecoder = 0;
  awaitingKeyframe = false;
  keyframeRequested = false;
}

// Gives up everything the decoder and the pacer still hold, since none of it will be shown, and tells the PC which frames those
// were. Decoding starts again with the next keyframe.
function abandonDecoder() {
  if (decoder && decoder.state !== "closed") decoder.close();
  for (const frame of pacer.drain()) frame.close();
  for (const frameId of [...traces.keys()]) {
    counts.dropped++;
    report(frameId, 0n);
  }
  framesInDecoder = 0;
  awaitingKeyframe = true;
  keyframeRequested = false;
}

// A frame that is not decoded at all. The PC still learns when it arrived, and that it was not shown.
function dropOnArrival(frameId, receivedNs) {
  counts.dropped++;
  send(PacketType.FrameStats, BigInt(frameId), int64Payload([receivedNs, 0n, 0n, 0n]));
}

function onVideo(frameId, keyframe, payload, receivedNs) {
  const now = performance.now();
  if (!guard.isDrawing(now, lastDrawMs)) {
    abandonDecoder();
    dropOnArrival(frameId, receivedNs);
    return;
  }
  if (!awaitingKeyframe && guard.shouldStartOver(now, framesInDecoder)) {
    show(`the decoder fell ${framesInDecoder} frames behind: starting again from a fresh picture`);
    abandonDecoder();
  }
  if (awaitingKeyframe) {
    if (!keyframe) {
      requestKeyframe();
      dropOnArrival(frameId, receivedNs);
      return;
    }
    startDecoder(payload);
  }
  if (traces.size >= MAX_TRACED_FRAMES) traces.delete(traces.keys().next().value);
  traces.set(frameId, { received: receivedNs, queued: nowNs(), decoded: 0n, releasedMs: now });
  framesInDecoder++;
  decoder.decode(new EncodedVideoChunk({ type: keyframe ? "key" : "delta", timestamp: frameId, data: payload }));
}

// The PC learns at once when a frame arrived, while the frame itself may wait for its sound. The payload is a view into the
// message's own buffer, so it is held as it is.
function onVideoArrived(frameId, keyframe, payload, receivedNs) {
  send(PacketType.FrameArrived, BigInt(frameId), int64Payload([receivedNs]));
  hold.add({ frameId, keyframe, payload, receivedNs }, performance.now());
}

// Hands the held frames whose time has come to the decoder. It runs after every message, so that a frame that need not wait goes
// on at once, and at every draw callback; a timer covers the time in between, and no frame waits for a timer that fires late.
function releaseDueFrames() {
  for (const { frameId, keyframe, payload, receivedNs } of hold.due(performance.now())) {
    try {
      onVideo(frameId, keyframe, payload, receivedNs);
    } catch (error) {
      // As for a message. Here the error would otherwise end the draw callbacks, or lose the frames released after this one.
      show(`stream error: ${error.message}`);
    }
  }
  if (releaseTimer === null && hold.nextDueMs() !== null) {
    // Rounded up: a timer counts whole milliseconds, and one that fired early would find nothing due.
    releaseTimer = setTimeout(() => {
      releaseTimer = null;
      releaseDueFrames();
    }, Math.ceil(hold.nextDueMs() - performance.now()));
  }
}

function report(frameId, presentNs) {
  const trace = traces.get(frameId);
  traces.delete(frameId);
  if (trace) {
    send(PacketType.FrameStats, BigInt(frameId), int64Payload([trace.received, trace.queued, trace.decoded, presentNs]));
  }
}

function onDecoded(frame) {
  framesInDecoder = Math.max(0, framesInDecoder - 1);
  const trace = traces.get(frame.timestamp);
  if (!trace) {
    frame.close();
    return;
  }
  trace.decoded = nowNs();
  pacer.add(frame, performance.now());
}

function draw(vsyncMs) {
  // Before any frame is released: otherwise, in the first callback after the page was hidden, the decode guard would drop it.
  lastDrawMs = performance.now();
  releaseDueFrames();
  const { frame, late, skipped } = pacer.next(lastDrawMs);
  for (const given of skipped) {
    counts.skipped++;
    report(given.timestamp, 0n);
    given.close();
  }
  if (frame) {
    if (frame.displayWidth <= canvas.width && frame.displayHeight <= canvas.height) {
      context.drawImage(frame, 0, 0);
    } else {
      // Only while the stream and the window disagree, as when the window changed size after the monitor was made.
      context.drawImage(frame, 0, 0, canvas.width, canvas.height);
    }
    counts.drawn++;
    counts.late += late ? 1 : 0;
    noteDrawDelay(frame.timestamp);
    report(frame.timestamp, toNs(vsyncMs));
    frame.close();
  }
  requestAnimationFrame(draw);
}

// How long the frame drawn now took from leaving the hold to being drawn.
function noteDrawDelay(frameId) {
  const trace = traces.get(frameId);
  if (trace) {
    drawDelays.push(lastDrawMs - trace.releasedMs);
    if (drawDelays.length > DRAW_DELAYS_KEPT) drawDelays.shift();
  }
}

async function startAudio(sampleRate) {
  if (audioContext.sampleRate !== sampleRate) {
    await audioContext.close();
    audioContext = new AudioContext({ sampleRate, latencyHint: "interactive" });
  }
  await audioContext.audioWorklet.addModule("pcm-player.js");
  player = new AudioWorkletNode(audioContext, "pcm-player", {
    numberOfInputs: 0,
    outputChannelCount: [2],
    // What the browser passes on to the sound device in one go is what it asks the player for in one go.
    processorOptions: { takenAtOnce: Math.round((audioContext.baseLatency || 0) * sampleRate) },
  });
  player.port.onmessage = (event) => {
    const first = audioStats === null;
    audioStats = event.data;
    // A link starts without a hold and takes the whole of it once it knows how long its sound waits; then the hold follows.
    if (first) applyPictureHold(); else hold.follow(holdTargetMs());
  };
  player.connect(audioContext.destination);
  // The switch joins the other controls if they are shown, now that there is sound for the picture to wait for.
  waitButton.hidden = exitButton.hidden;
  if (audioContext.state !== "running") await audioContext.resume().catch(() => {});
}

function onAudio(payload, sentNs) {
  if (player) {
    // A copy, so the samples start on a fresh, aligned buffer that can be handed over without another copy.
    const samples = new Float32Array(payload.slice().buffer);
    player.port.postMessage({ samples, sentMs: Number(sentNs) / 1e6 }, [samples.buffer]);
  }
}

// What the browser and the device add after the page has handed the sound over, as far as the browser says. The page cannot
// shorten it.
function soundOutputMs() {
  return audioContext ? Math.round(((audioContext.baseLatency || 0) + (audioContext.outputLatency || 0)) * 1000) : 0;
}

// How much longer a frame takes from leaving the hold to being drawn than the sound delay test's flash takes to be painted. A
// frame is decoded and then waits for its draw callback; the flash only waits for the next paint, half a frame away on average.
function drawingTakesLongerMs() {
  return drawDelays.length === 0 ? 0 : Math.max(0, middleOf(drawDelays) - framePeriodMs / 2);
}

// How long frames wait so that the picture is seen when its sound is heard: as long as sound waits in the page, plus how much
// later this device plays sound than it shows a picture drawn at the same moment, less how much longer a frame takes to be drawn
// than the test's flash. Nothing without sound, without the test's result, or before the page knows how long sound waits.
function holdTargetMs() {
  if (!pictureWaits || player === null || soundDelayTestMs === null || audioStats === null) return 0;
  return Math.max(0, audioStats.aheadMs + soundDelayTestMs - drawingTakesLongerMs());
}

// The picture takes its new hold at once. With one shorter by more than a frame, or none, the frames that still wait would reach
// the decoder together, up to a quarter of a second of them: they are given up instead and the picture starts again from a
// fresh one, which is seen sooner than the last of them would have been.
function applyPictureHold() {
  const targetMs = holdTargetMs();
  if (hold.heldMs - targetMs > framePeriodMs && hold.nextDueMs() !== null) {
    for (const { frameId, receivedNs } of hold.drain()) dropOnArrival(frameId, receivedNs);
    abandonDecoder();
    requestKeyframe();
  }
  hold.jumpTo(targetMs);
  labelWaitButton();
}

async function onStart(start) {
  mimeType = start.codec;
  if (start.sampleRate) await startAudio(Number(start.sampleRate));
  send(PacketType.Ready, 0n);
  show(`${start.codec} ${start.width}x${start.height} at ${Number(start.refreshHz).toFixed(3)} Hz`);
}

function onMessage(event) {
  try {
    handle(decodePacket(new Uint8Array(event.data)), nowNs());
  } catch (error) {
    show(`stream error: ${error.message}`);
  }
  releaseDueFrames();
}

function handle(packet, receivedNs) {
  switch (packet.type) {
    case PacketType.VideoFrame:
      onVideoArrived(Number(packet.timestamp), (packet.flags & FLAG_KEYFRAME) !== 0, packet.payload, receivedNs);
      break;
    case PacketType.AudioPcm:
      onAudio(packet.payload, packet.timestamp);
      break;
    case PacketType.Ping:
      send(PacketType.Pong, packet.timestamp, int64Payload([nowNs()]));
      break;
    case PacketType.Start:
      onStart(parseKeyValues(new TextDecoder().decode(packet.payload))).catch((error) => show(`cannot start: ${error.message}`, 600));
      break;
    case PacketType.Welcome:
      show(`${parseKeyValues(new TextDecoder().decode(packet.payload)).pc} is starting the monitor...`, 3600);
      break;
    case PacketType.Goodbye:
      goodbye = parseKeyValues(new TextDecoder().decode(packet.payload));
      break;
  }
}

// Why the PC ended the link, for whoever stands in front of the screen.
function farewell({ reason, pc, detail }) {
  switch (reason) {
    case "busy":
      return `${pc} is showing on ${detail}.\ntap to move the monitor here`;
    case "paused":
      return `${pc} takes no screens right now: it was paused from its tray icon.\ntap to try again`;
    case "stopped":
      return `The monitor was stopped on ${pc}.\ntap to connect again`;
    default:
      return `${pc} could not start the monitor:\n${detail || reason}\ntap to try again`;
  }
}

// Asked by a tap on the screen that the PC called busy, and good for the one attempt that follows.
function takeOverWasAsked() {
  try {
    const asked = sessionStorage.getItem(TAKE_OVER_KEY) !== null;
    sessionStorage.removeItem(TAKE_OVER_KEY);
    return asked;
  } catch {
    return false;
  }
}

function askToTakeOver() {
  try {
    sessionStorage.setItem(TAKE_OVER_KEY, "1");
  } catch {
    // Without storage the next attempt asks politely again, and the PC says busy again.
  }
}

function remembered(key) {
  try {
    return localStorage.getItem(key);
  } catch {
    // A browser without storage does not remember.
    return null;
  }
}

function remember(key, value) {
  try {
    localStorage.setItem(key, value);
  } catch {
    // Without storage the value lasts until the page loads again.
  }
}

// A browser tells a page nothing about a WebSocket handshake that was refused, so the page asks the PC why.
async function showWhyNotConnected() {
  try {
    const answer = await fetch("/access", { cache: "no-store" });
    if (answer.status === 403) {
      show(`${await answer.text()}\ntap to try again`, 3600);
      return;
    }
  } catch {
    // Nothing answered, which is what a PC without Android USB Monitor running does.
  }
  show("Could not connect: Android USB Monitor is not running on the PC.\ntap to try again", 3600);
}

function connect(hello) {
  socket = new WebSocket(`${location.protocol === "https:" ? "wss" : "ws"}://${location.host}/ws`);
  socket.binaryType = "arraybuffer";
  socket.onopen = () => {
    opened = true;
    send(PacketType.Hello, 0n, new TextEncoder().encode(hello));
  };
  socket.onmessage = onMessage;
  socket.onclose = (event) => {
    exitButton.hidden = true;
    syncButton.hidden = true;
    waitButton.hidden = true;
    if (exiting) {
      show("Stopped: the PC has unplugged this monitor.\ntap to start again", 3600);
    } else if (!opened) {
      showWhyNotConnected();
    } else if (goodbye) {
      show(farewell(goodbye), 3600);
    } else {
      show(`disconnected${event.reason ? `: ${event.reason}` : ""}\ntap to reload`, 3600);
    }
    document.addEventListener("click", () => {
      if (!exiting && goodbye?.reason === "busy") askToTakeOver();
      location.reload();
    }, { once: true });
  };
}

// Ending the stream is what unplugs the monitor: the session on the PC ends when its link does.
function exit(event) {
  event.stopPropagation();
  exiting = true;
  exitButton.hidden = true;
  syncButton.hidden = true;
  waitButton.hidden = true;
  socket?.close(1000, "stopped on the screen");
}

// The PC's sound is taken off the output for as long as the test runs, or it would be in the way of the click. The test starts
// from its last result. It only measures: the picture waits for the sound by the new result if it was waiting already, or if
// the switch asked for the test (`thenWait`).
function testSoundDelay(event, thenWait = false) {
  event.stopPropagation();
  syncButton.hidden = true;
  waitButton.hidden = true;
  player?.disconnect();
  runSyncTest(audioContext, syncPanel, (heldBackMs) => {
    player?.connect(audioContext.destination);
    soundDelayTestMs = heldBackMs;
    pictureWaits ||= thenWait;
    remember(SOUND_DELAY_KEY, String(heldBackMs));
    applyPictureHold();
    const heldMs = Math.round(hold.heldMs);
    const waiting = heldMs > 0 ? `the picture now waits ${heldMs} ms for the sound` : "the picture waits for the sound from now on";
    show(`sound delay test: flash and click came together with the flash held back by ${heldBackMs} ms\n` +
      (pictureWaits ? waiting : "the picture does not wait for the sound unless its switch is turned on"));
  }, soundDelayTestMs ?? 0);
}

// Without the test's result there is nothing to hold the picture by, so the test runs first. The switch is not remembered:
// the next time the page starts, the picture does not wait.
function togglePictureWait(event) {
  event.stopPropagation();
  if (soundDelayTestMs === null) {
    testSoundDelay(event, true);
    return;
  }
  pictureWaits = !pictureWaits;
  applyPictureHold();
}

function labelWaitButton() {
  waitButton.textContent = pictureWaits ? `Picture waits for sound: on, ${Math.round(hold.heldMs)} ms` : "Picture waits for sound: off";
}

function showControls() {
  hud.hidden = false;
  exitButton.hidden = false;
  syncButton.hidden = audioContext === null;
  waitButton.hidden = player === null;
  labelWaitButton();
  hudUntil = performance.now() + HUD_SECONDS * 1000;
}

function reportEverySecond() {
  let lastDrawn = 0;
  setInterval(() => {
    const drawn = counts.drawn - lastDrawn;
    lastDrawn = counts.drawn;
    const heldMs = Math.round(hold.heldMs);
    const picture = heldMs > 0 ? `, picture waits ${heldMs} ms for it` : "";
    const audio = audioStats ? `sound waits ${audioStats.aheadMs} ms here and ${soundOutputMs()} ms in the browser and the device${picture}, ` +
      `late packets heard ${audioStats.underruns}, skipped ${audioStats.discardedFrames}` : "no audio";
    if (performance.now() < hudUntil && socket?.readyState === WebSocket.OPEN) {
      hud.textContent = `${canvas.width}x${canvas.height} ${drawn} fps, late ${counts.late}, skipped ${counts.skipped}, dropped ${counts.dropped}, ` +
        `started over ${guard.startOvers}, in decoder ${framesInDecoder}\n${audio}`;
      labelWaitButton();
    } else if (performance.now() >= hudUntil) {
      hud.hidden = true;
      exitButton.hidden = true;
      syncButton.hidden = true;
      waitButton.hidden = true;
    }
  }, 1000);
}

// Text messages are no packets: the PC writes the latest into the session's log with its own report, so what the car hears and
// shows can be read on the PC.
function sendStatsToPc() {
  setInterval(() => {
    if (socket?.readyState === WebSocket.OPEN) {
      const pictureHeldMs = Math.round(hold.heldMs);
      socket.send(JSON.stringify({
        ...counts, startOvers: guard.startOvers, inDecoder: framesInDecoder, audio: audioStats, audioOutMs: soundOutputMs(),
        audioBaseMs: Math.round((audioContext?.baseLatency || 0) * 1000), ...(soundDelayTestMs === null ? {} : { soundDelayTestMs }),
        ...(pictureHeldMs === 0 ? {} : { pictureHeldMs }),
      }));
    }
  }, STATS_INTERVAL_MS);
}

async function start() {
  startButton.hidden = true;
  // Made inside the tap, since browsers let sound start only from a user gesture.
  audioContext = new AudioContext({ latencyHint: "interactive" });
  keepScreenOn();
  document.addEventListener("visibilitychange", () => { if (document.visibilityState === "visible") keepScreenOn(); });
  if (!window.isSecureContext || typeof VideoDecoder === "undefined") {
    show("This page needs HTTPS: browsers decode video only on secure pages.", 3600);
    return;
  }
  show("measuring the screen...");
  const size = await devicePixelSize();
  canvas.width = size.width;
  canvas.height = size.height;
  // NV12 and the encoders work in 2x2 blocks, so the monitor is the largest even area; a leftover pixel line stays black.
  const monitor = { width: size.width & ~1, height: size.height & ~1 };
  const refreshHz = await measureRefreshHz();
  guard = new DecodeGuard(refreshHz);
  framePeriodMs = 1000 / refreshHz;
  const { widthMm, heightMm } = physicalSizeMm(monitor);
  const hello = keyValueText({
    protocol: 2,
    manufacturer: "Web",
    model: displayName,
    deviceId: deviceId(),
    panelWidth: monitor.width,
    panelHeight: monitor.height,
    surfaceWidth: monitor.width,
    surfaceHeight: monitor.height,
    refreshHz: refreshHz.toFixed(5),
    widthMm: widthMm.toFixed(1),
    heightMm: heightMm.toFixed(1),
    audioSampleRate: audioContext.sampleRate,
    hevcDecoder: "WebCodecs",
    hevcCoversNative: await decodesInHardware("hvc1.1.6.L153.B0", monitor),
    avcDecoder: "WebCodecs",
    avcCoversNative: await decodesInHardware("avc1.640033", monitor),
    devicePixelRatio,
    userAgent: navigator.userAgent,
    ...(takeOverWasAsked() ? { takeOver: true } : {}),
  });
  show(`${monitor.width}x${monitor.height} at ${refreshHz.toFixed(3)} Hz, ${widthMm.toFixed(0)} x ${heightMm.toFixed(0)} mm\nconnecting...`);
  // Parsed rather than converted, so that nothing stored stays no result instead of becoming one of 0 ms.
  const rememberedDelayMs = Number.parseFloat(remembered(SOUND_DELAY_KEY));
  soundDelayTestMs = Number.isFinite(rememberedDelayMs) ? rememberedDelayMs : null;
  window.addEventListener("resize", () => show("the window changed size: reload so the monitor matches it", 3600));
  document.addEventListener("click", showControls);
  exitButton.addEventListener("click", exit);
  syncButton.addEventListener("click", testSoundDelay);
  waitButton.addEventListener("click", togglePictureWait);
  connect(hello);
  showControls();
  reportEverySecond();
  sendStatsToPc();
  lastDrawMs = performance.now();
  requestAnimationFrame(draw);
}

startButton.addEventListener("click", () => start().catch((error) => show(`cannot start: ${error.message}`, 3600)), { once: true });
