// Holds frames back, so that the picture is seen when the sound that came with it is heard.
//
// Sound cannot be heard sooner than the page's queue and the device's sound output let it, and in some browsers that is far longer
// than a picture takes to be seen: in the car this client was written for, about a quarter of a second longer. So the picture
// waits instead. Every frame is due a set time after it arrived, the hold, and never before the frame that arrived before it, so
// that frames keep their order.
//
// How long sound takes drifts as its queue follows the link. While the hold changes, the picture plays faster or slower, so a new
// hold is reached gradually, and at once only when that is asked for, as when the setting is switched.

// How much faster or slower than real time the picture may play while its hold changes: too little to be seen. Sound bends its
// speed in the same way to change how long it waits, by BEND in playout-queue.js.
const BEND = 0.02;

export class PictureHold {
  #waiting = [];
  #heldMs = 0;
  #targetMs = 0;
  // The first frame takes the target at once: there is no picture yet whose speed it would change.
  #lastArrivedMs = -Infinity;

  // The hold in effect: what the last frame was given, or what was asked for at once since.
  get heldMs() {
    return this.#heldMs;
  }

  // A frame has arrived, at `arrivedMs` on the page's clock. Any object will do.
  add(item, arrivedMs) {
    const most = BEND * (arrivedMs - this.#lastArrivedMs);
    this.#heldMs = Math.max(this.#heldMs - most, Math.min(this.#heldMs + most, this.#targetMs));
    this.#lastArrivedMs = arrivedMs;
    this.#waiting.push({ item, arrivedMs, dueMs: arrivedMs + this.#heldMs });
  }

  // The frames that are due at `nowMs`, in order. They are no longer held. A frame that would be due sooner than one held before
  // it, after the hold shrank at once, waits for that one.
  due(nowMs) {
    const items = [];
    while (this.#waiting.length > 0 && this.#waiting[0].dueMs <= nowMs) {
      items.push(this.#waiting.shift().item);
    }
    return items;
  }

  // When the first frame still held is due, or null when none is held.
  nextDueMs() {
    return this.#waiting.length > 0 ? this.#waiting[0].dueMs : null;
  }

  // Every frame still held, in order. They are no longer held.
  drain() {
    const items = this.#waiting.map((entry) => entry.item);
    this.#waiting = [];
    return items;
  }

  // The hold moves toward `targetMs` with the frames that arrive from now on.
  follow(targetMs) {
    this.#targetMs = targetMs;
  }

  // The hold is `targetMs` from the next frame on. Frames already held keep their times: whoever wants none of them to wait any
  // more takes them with `drain`.
  jumpTo(targetMs) {
    this.#heldMs = targetMs;
    this.#targetMs = targetMs;
  }
}
