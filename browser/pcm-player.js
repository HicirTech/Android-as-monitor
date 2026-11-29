// Plays the PC's interleaved stereo float32. How long it waits before it is played is the business of playout-queue.js.
import { PlayoutQueue } from "./playout-queue.js";

class PcmPlayer extends AudioWorkletProcessor {
  constructor(options) {
    super();
    this.queue = new PlayoutQueue(sampleRate, options.processorOptions.takenAtOnce);
    this.lastReport = currentTime;
    // How many frames the browser asked for in one go: blocks that follow each other within 2 ms were asked for together.
    this.takenNow = 0;
    this.takenAtMs = 0;
    this.mostTaken = 0;
    this.port.onmessage = (event) => this.queue.push(event.data.samples, event.data.sentMs);
  }

  process(inputs, outputs) {
    const [left, right] = outputs[0];
    this.queue.pull(left, right);
    const nowMs = Date.now();
    if (nowMs - this.takenAtMs > 2) this.takenNow = 0;
    this.takenNow += left.length;
    this.takenAtMs = nowMs;
    this.mostTaken = Math.max(this.mostTaken, this.takenNow);
    if (currentTime - this.lastReport >= 1) {
      this.lastReport = currentTime;
      this.port.postMessage({ ...this.queue.stats(), takenMs: Math.round((this.mostTaken / sampleRate) * 1000) });
      this.mostTaken = 0;
    }
    return true;
  }
}

registerProcessor("pcm-player", PcmPlayer);
