// Keeps the screen from showing an old picture.
//
// A decoder that falls behind never makes it up by itself: frames keep arriving at the rate it decodes them, so it stays as far
// behind as its worst moment left it, and one that is a little too slow falls further behind for ever. A stalled link that
// delivers a second of frames at once does it, and so does a page that is not being drawn: the browser stops the draw callbacks
// of a hidden page, nobody takes the decoder's pictures, and the decoder stops taking frames.
//
// So frames are dropped while nothing draws them, and when the decoder holds more than a short stretch of frames, everything it
// holds is dropped too. Either way the picture starts again from a keyframe, which is the only frame a decoder can start from.

// How far behind the decoder may be before what it holds is given up.
const MAX_BACKLOG_MS = 150;
// At a low refresh rate that stretch is only a few frames, and a decoder may hold a few in normal work.
const MIN_BACKLOG_FRAMES = 8;
// A decoder that cannot keep pace at all would otherwise start over several times a second, and a keyframe is the most work a
// frame can be. Once a second it falls up to a second behind, and still shows something.
const MIN_START_OVER_INTERVAL_MS = 1000;
// A page that is shown gets a draw callback every vsync. One that gets fewer than four a second is hidden or throttled.
const DRAW_STALLED_MS = 250;

export class DecodeGuard {
  #mostFrames;
  #lastStartOverMs = -Infinity;
  #startOvers = 0;

  constructor(refreshHz) {
    this.#mostFrames = Math.max(MIN_BACKLOG_FRAMES, Math.round((refreshHz * MAX_BACKLOG_MS) / 1000));
  }

  // How often the decoder fell behind and the picture started over.
  get startOvers() {
    return this.#startOvers;
  }

  // Whether anything draws the frames, judged by when the last draw callback ran.
  isDrawing(nowMs, lastDrawMs) {
    return nowMs - lastDrawMs < DRAW_STALLED_MS;
  }

  // Asked as each frame arrives, with the number of frames the decoder has taken and not yet given back. True when all of them
  // should be dropped now, which counts as starting over.
  shouldStartOver(nowMs, framesInDecoder) {
    if (framesInDecoder <= this.#mostFrames || nowMs - this.#lastStartOverMs < MIN_START_OVER_INTERVAL_MS) {
      return false;
    }
    this.#lastStartOverMs = nowMs;
    this.#startOvers++;
    return true;
  }
}
