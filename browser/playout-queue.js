// Decides how long the PC's sound waits in the page before it is played: as short as the link and the browser allow, found by
// measuring, so that sound is not held back longer than the picture is.
//
// Sound arrives in packets and is played out steadily, so some of it has to wait: enough that the latest packet still finds sound
// ahead of it. How late packets come differs from link to link, and how much a browser takes at once differs from device to device
// (128 frames on a desktop, 2048 in the car this client was written for). So the queue measures instead of assuming: for every
// packet it notes how much sound was still ahead of it. The least of those over the last while is the room to spare. Room beyond
// a few milliseconds is taken away by playing a little faster; a packet that finds too little makes the queue play a little
// slower; and a packet that comes after the queue ran dry moves everything behind it back by exactly as much as was missing.

// What the latest packet should still find ahead of it: this much, or this share of how far apart the earliest and the latest
// packets find the queue, where that is more. A browser that takes its sound in large pieces, or a link that delivers very
// unevenly, needs more room for the same safety.
const LEAST_AHEAD_MS = 5;
const LEAST_SHARE_OF_SPREAD = 0.2;
// Room to spare beyond that is taken away half at a time, each half only after the one before has stood for as long as lateness
// is remembered, and only while it is worth a change of speed.
const SPARE_WORTH_TRIMMING_MS = 3;
// Before anything is known about the link: the level this client used when its queue was fixed, or what the browser takes at
// once and one packet more where that is longer.
const FIRST_AHEAD_MS = 40;
// A wait longer than this is no late packet any more: the link stood still, or the page did. What arrives after it is played
// at the level from before, and what piled up meanwhile is not played at all.
const OUTAGE_MS = 100;
// How long a packet's lateness is remembered. It doubles when a packet comes too late after all, up to the longest, and halves
// again after this many times its length without one.
const SHORTEST_MEMORY_S = 10;
const LONGEST_MEMORY_S = 160;
const QUIET_MEMORIES_TO_FORGET = 30;
// The PC stamps every packet. One that was sent this much later than its sound's place in the stream follows a pause in the PC's
// own sound, which is no fault of the link.
const PC_PAUSE_MS = 20;
// How much faster or slower sound is played to change its wait: small enough not to be heard as a change of pitch.
const BEND = 0.01;
const LARGE_BEND = 0.02;
const LARGE_SPARE_MS = 20;
// How far back the report of how long sound waits looks.
const RECENT_SECONDS = 3;
// What arrives in one go after the link stood still finds the queue as no packet does while the link runs.
const SECONDS_LEFT_OUT_AFTER_AN_OUTAGE = 2;

export class PlayoutQueue {
  #rate;
  #takenAtOnce;
  #chunks = [];
  // Where in the first chunk the next frame is, in samples.
  #offset = 0;
  // Frames that have arrived and not been taken yet.
  #queued = 0;
  #playing = false;
  // Frames of silence still to play before the queue starts.
  #countdown = 0;
  #everPlayed = false;
  // Frames of silence played since the queue ran dry.
  #dry = 0;
  // The two frames between which the output is, and how far it is from the first to the second.
  #a = [0, 0];
  #b = [0, 0];
  #phase = 0;
  // Frames still to take away by playing faster, or to add by playing slower.
  #toTrim = 0;
  #toStretch = 0;
  // Frames by which everything was moved forward since the start, by playing faster or dropping, less those it was moved back.
  // What a packet found ahead of it is kept with this added, so that it can be compared with what a packet finds now.
  #shift = 0;
  #clock = 0;
  #secondStart = 0;
  #trimmedAtClock = -Infinity;
  #lowNow = Infinity;
  #highNow = -Infinity;
  #lows = [];
  #highs = [];
  #memorySeconds = SHORTEST_MEMORY_S;
  #quietSeconds = 0;
  #resumeAhead;
  #least;
  #spare = null;
  #expectedSentMs = null;
  // Seconds still to leave out of what is remembered, after sound that piled up arrived in one go.
  #secondsToLeaveOut = 0;
  // When a packet last came too late, and how much room what followed it was given.
  #lastLateClock = -Infinity;
  #lastRoom = 0;
  lateGaps = 0;
  pauses = 0;
  discardedFrames = 0;

  // `takenAtOnce` is how many frames the browser asks for in one go, as far as it says: blocks of 128 on a desktop, sixteen of
  // them together where the sound device has a long buffer.
  constructor(sampleRate, takenAtOnce = 0) {
    this.#rate = sampleRate;
    this.#takenAtOnce = takenAtOnce > 0 ? takenAtOnce : 0;
    this.#resumeAhead = this.#frames(FIRST_AHEAD_MS);
    this.#least = this.#frames(LEAST_AHEAD_MS);
  }

  #frames(ms) {
    return Math.round((this.#rate * ms) / 1000);
  }

  #ms(frames) {
    return (frames / this.#rate) * 1000;
  }

  // How many frames are played before a packet that arrives now.
  ahead() {
    return this.#queued + this.#countdown;
  }

  // A packet of interleaved stereo samples has arrived. `sentMs` is the PC's clock when it sent the packet.
  push(samples, sentMs) {
    const frames = samples.length >> 1;
    if (frames === 0) return;
    const afterPcPause = this.#expectedSentMs !== null && sentMs - this.#expectedSentMs > PC_PAUSE_MS;
    this.#expectedSentMs = sentMs + this.#ms(frames);
    if (!this.#playing && this.#countdown === 0) {
      if (this.#everPlayed && !afterPcPause && this.#dry <= this.#frames(OUTAGE_MS)) {
        // This packet came too late, by as much as the queue stood dry. It, and with it everything after it, now plays that much
        // later, so that the next packet as late as this one finds sound ahead of it. A second one within a second means a link
        // that falls further behind with every packet: then the room doubles each time, so that a few gaps are heard and not one
        // for every packet.
        const again = this.#clock - this.#lastLateClock < this.#rate;
        this.#lastLateClock = this.#clock;
        this.#lastRoom = again ? Math.min(2 * (this.#lastRoom + this.#dry), this.#frames(OUTAGE_MS)) : this.#least;
        this.#countdown = this.#lastRoom;
        this.#shift -= this.#dry + this.#countdown;
        this.lateGaps++;
        if (!again) this.#memorySeconds = Math.min(LONGEST_MEMORY_S, this.#memorySeconds * 2);
        this.#quietSeconds = 0;
      } else {
        // The first sound, or sound after a pause or an outage: it starts at the level that was enough before.
        if (this.#everPlayed) {
          this.pauses++;
          this.#secondsToLeaveOut = SECONDS_LEFT_OUT_AFTER_AN_OUTAGE;
        } else {
          // The queue swings by what the browser takes at once and by what a packet brings.
          const swing = this.#takenAtOnce + frames;
          this.#least = Math.max(this.#least, Math.round(LEAST_SHARE_OF_SPREAD * swing));
          this.#resumeAhead = Math.max(this.#resumeAhead, swing + this.#least);
        }
        this.#countdown = this.#resumeAhead;
        this.#forget();
      }
    }
    const ahead = this.ahead();
    this.#lowNow = Math.min(this.#lowNow, ahead + this.#shift);
    this.#highNow = Math.max(this.#highNow, ahead + this.#shift);
    if (this.#playing && ahead < this.#least / 2) {
      this.#toStretch = Math.max(this.#toStretch, this.#least - ahead);
      this.#toTrim = 0;
    }
    this.#chunks.push(samples);
    this.#queued += frames;
    this.#dropWhatPiledUp();
  }

  // Fills one block of output.
  pull(left, right) {
    for (let i = 0; i < left.length; i++) {
      this.#clock++;
      if (!this.#playing) {
        left[i] = 0;
        right[i] = 0;
        if (this.#countdown === 0) {
          this.#dry++;
        } else if (--this.#countdown === 0) {
          this.#start();
        }
        continue;
      }
      left[i] = this.#a[0] + (this.#b[0] - this.#a[0]) * this.#phase;
      right[i] = this.#a[1] + (this.#b[1] - this.#a[1]) * this.#phase;
      this.#advance();
    }
    if (this.#clock - this.#secondStart >= this.#rate) {
      this.#secondStart = this.#clock;
      this.#closeSecond();
    }
  }

  // For the page's overlay and the PC's log.
  stats() {
    // What the earliest packets of the last seconds found ahead of them is how long sound waits in the page.
    let high = this.#highNow;
    for (let index = Math.max(0, this.#highs.length - RECENT_SECONDS); index < this.#highs.length; index++) {
      high = Math.max(high, this.#highs[index]);
    }
    const waiting = high === -Infinity ? this.ahead() : high - this.#shift;
    return {
      queuedMs: Math.round(this.#ms(this.#queued)),
      // How long sound waits in the page before it plays, and how much of that the latest packets did not need.
      aheadMs: Math.round(this.#ms(waiting) * 10) / 10,
      spareMs: this.#spare === null ? null : Math.round(this.#ms(this.#spare) * 10) / 10,
      memoryS: this.#memorySeconds,
      // Times a listener heard the sound stop because a packet came too late, and times it ended or the link stood still.
      underruns: this.lateGaps,
      pauses: this.pauses,
      discardedFrames: this.discardedFrames,
    };
  }

  #take(into) {
    const chunk = this.#chunks[0];
    into[0] = chunk[this.#offset];
    into[1] = chunk[this.#offset + 1];
    this.#offset += 2;
    this.#queued--;
    if (this.#offset >= chunk.length) {
      this.#chunks.shift();
      this.#offset = 0;
    }
  }

  #start() {
    if (this.#queued === 0) return;
    this.#playing = true;
    this.#everPlayed = true;
    this.#take(this.#a);
    this.#b[0] = this.#a[0];
    this.#b[1] = this.#a[1];
    if (this.#queued > 0) this.#take(this.#b);
    this.#phase = 0;
  }

  // Moves on by one output frame, which is one frame of the queue unless sound is being played faster or slower.
  #advance() {
    let step = 1;
    let bending = true;
    if (this.#toStretch > 0) {
      step = 1 - BEND;
      this.#toStretch -= BEND;
    } else if (this.#toTrim > 0) {
      const bend = this.#toTrim > this.#frames(LARGE_SPARE_MS) ? LARGE_BEND : BEND;
      step = 1 + bend;
      this.#toTrim -= bend;
    } else if (this.#phase !== 0) {
      // Not between two frames for good: on until the next whole frame is reached, where plain playing leaves every sample as it
      // came.
      step = 1 + BEND;
      bending = false;
    }
    this.#phase += step;
    let taken = 0;
    while (this.#phase >= 1) {
      this.#phase -= 1;
      if (this.#queued === 0) {
        this.#playing = false;
        this.#dry = 0;
        this.#phase = 0;
        this.#toStretch = 0;
        break;
      }
      this.#a[0] = this.#b[0];
      this.#a[1] = this.#b[1];
      this.#take(this.#b);
      taken++;
    }
    if (!bending && this.#phase < BEND) this.#phase = 0;
    this.#shift += taken - 1;
  }

  // More than an outage's worth beyond the level sound starts at is sound from before the link stood still, or the page did:
  // the oldest of it is given up, so that what plays is what the PC plays now. A page that stood still took no sound either,
  // so the queue never ran dry and has not started over: it does so here. What packets found before that says nothing about
  // the packets from here on, and kept, it would make every one of them look seconds late.
  #dropWhatPiledUp() {
    if (this.ahead() <= this.#resumeAhead + this.#frames(OUTAGE_MS)) return;
    let dropped = false;
    while (this.#chunks.length > 1 && this.ahead() - (this.#chunks[0].length - this.#offset) / 2 >= this.#resumeAhead) {
      const frames = (this.#chunks.shift().length - this.#offset) / 2;
      this.#offset = 0;
      this.#queued -= frames;
      this.#shift += frames;
      this.discardedFrames += frames;
      dropped = true;
    }
    if (!dropped) return;
    this.#secondsToLeaveOut = SECONDS_LEFT_OUT_AFTER_AN_OUTAGE;
    this.#forget();
  }

  #forget() {
    this.#lows = [];
    this.#highs = [];
    this.#lowNow = Infinity;
    this.#highNow = -Infinity;
    this.#spare = null;
    this.#toTrim = 0;
    this.#toStretch = 0;
    this.#trimmedAtClock = -Infinity;
  }

  #closeSecond() {
    if (this.#secondsToLeaveOut > 0) {
      this.#secondsToLeaveOut--;
      this.#lowNow = Infinity;
      this.#highNow = -Infinity;
    }
    if (this.#lowNow !== Infinity) {
      this.#lows.push(this.#lowNow);
      this.#highs.push(this.#highNow);
      if (this.#lows.length > LONGEST_MEMORY_S) {
        this.#lows.shift();
        this.#highs.shift();
      }
    }
    this.#lowNow = Infinity;
    this.#highNow = -Infinity;
    if (++this.#quietSeconds >= QUIET_MEMORIES_TO_FORGET * this.#memorySeconds && this.#memorySeconds > SHORTEST_MEMORY_S) {
      this.#memorySeconds /= 2;
      this.#quietSeconds = 0;
    }
    const remembered = Math.min(this.#lows.length, this.#memorySeconds);
    if (remembered === 0) return;
    let low = Infinity;
    let high = -Infinity;
    for (let index = this.#lows.length - remembered; index < this.#lows.length; index++) {
      low = Math.min(low, this.#lows[index]);
      high = Math.max(high, this.#highs[index]);
    }
    const wholeMemory = this.#lows.length >= this.#memorySeconds;
    const least = Math.max(this.#frames(LEAST_AHEAD_MS), Math.round(LEAST_SHARE_OF_SPREAD * (high - low)));
    this.#least = wholeMemory ? least : Math.max(this.#least, least);
    // Sound that starts again cannot know whether its first packet is an early or a late one, so it starts as far ahead as an
    // early one has to be for a late one to find enough.
    const resume = Math.min(this.#least + (high - low), this.#frames(OUTAGE_MS));
    this.#resumeAhead = wholeMemory ? resume : Math.max(this.#resumeAhead, resume);
    this.#spare = wholeMemory ? low - this.#shift - this.#least : null;
    const worth = this.#frames(SPARE_WORTH_TRIMMING_MS);
    const stoodLongEnough = this.#clock - this.#trimmedAtClock >= this.#memorySeconds * this.#rate;
    if (this.#toTrim <= 0 && wholeMemory && this.#spare > worth && this.#toStretch <= 0 && stoodLongEnough) {
      this.#toTrim = Math.max(this.#spare / 2, worth);
      this.#trimmedAtClock = this.#clock;
    }
  }
}
