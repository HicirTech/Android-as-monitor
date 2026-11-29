import { describe, expect, test } from "bun:test";
import { PlayoutQueue } from "./playout-queue.js";

const RATE = 48000;
const PACKET_FRAMES = 480;
const PACKET_MS = 10;

// Plays a stream of sound into a queue. The PC sends a packet every `packetEveryMs` unless `pcIsSilent` says it has nothing to
// play; a packet arrives `lateMs` after it was sent and never before the one sent before it; and the browser takes `takes` frames
// at a time. While `pageStands`, the page neither takes sound nor is handed a packet: what arrived meanwhile is handed to it in
// one go afterwards. Every sample is its own place in the stream, so the output shows what was played and what was not.
// Returns, for every packet, when it arrived and how many milliseconds of sound were ahead of it, and everything that was played.
function play({ seconds, lateMs = () => 0, takes = 128, packetEveryMs = PACKET_MS, pcIsSilent = () => false, pageStands = () => false,
                queue = new PlayoutQueue(RATE, takes) }) {
  const packets = [];
  let arrivesMs = 0;
  let place = 0;
  for (let index = 0, sentMs = 0; sentMs < seconds * 1000; index++, sentMs = index * packetEveryMs) {
    if (pcIsSilent(sentMs)) continue;
    arrivesMs = Math.max(arrivesMs, sentMs + lateMs(sentMs));
    const samples = new Float32Array(PACKET_FRAMES * 2);
    for (let frame = 0; frame < PACKET_FRAMES; frame++) {
      samples[frame * 2] = place;
      samples[frame * 2 + 1] = place++;
    }
    packets.push({ sentMs, arrivesMs, samples });
  }
  const arrivals = [];
  const played = [];
  // Wider than what a browser hands out, so that a place between two samples of a long stream is not rounded.
  const left = new Float64Array(128);
  const right = new Float64Array(128);
  let next = 0;
  for (let taken = 0; taken < seconds * RATE; taken += takes) {
    const nowMs = (taken / RATE) * 1000;
    if (pageStands(nowMs)) continue;
    for (; next < packets.length && packets[next].arrivesMs <= nowMs; next++) {
      queue.push(packets[next].samples, packets[next].sentMs);
      arrivals.push({ atMs: packets[next].arrivesMs, aheadMs: ((queue.ahead() - PACKET_FRAMES) / RATE) * 1000 });
    }
    for (let block = 0; block < takes; block += 128) {
      queue.pull(left, right);
      played.push(...left);
    }
  }
  return { queue, arrivals, played };
}

const between = (arrivals, fromSeconds, toSeconds) => arrivals.filter((arrival) => arrival.atMs >= fromSeconds * 1000 && arrival.atMs < toSeconds * 1000).map((arrival) => arrival.aheadMs);
const least = (values) => values.reduce((a, b) => Math.min(a, b), Infinity);
const most = (values) => values.reduce((a, b) => Math.max(a, b), -Infinity);

describe("how long sound waits in the page", () => {
  test("on a steady link it comes down from the first 40 ms to a few, half of what is to spare at a time, without a gap", () => {
    const { queue, arrivals } = play({ seconds: 70 });
    expect(arrivals[0].aheadMs).toBe(40);
    expect(most(between(arrivals, 12, 20))).toBeLessThan(26);
    expect(most(between(arrivals, 12, 20))).toBeGreaterThan(20);
    expect(most(between(arrivals, 55, 70))).toBeLessThan(12);
    expect(least(between(arrivals, 55, 70))).toBeGreaterThan(2);
    expect(queue.stats()).toMatchObject({ underruns: 0, pauses: 0, discardedFrames: 0 });
    expect(queue.stats().aheadMs).toBeLessThan(12);
  });

  test("where frames hold packets up by as much as 10 ms, the latest packet still finds sound ahead of it", () => {
    const { queue, arrivals } = play({ seconds: 70, lateMs: (sentMs) => (sentMs * 0.37) % 10 });
    expect(queue.stats().underruns).toBe(0);
    expect(least(between(arrivals, 55, 70))).toBeGreaterThan(2);
    // An early packet waits for as long as a late one may be late, and little more.
    expect(most(between(arrivals, 55, 70))).toBeLessThan(10 + 12);
  });

  test("a browser that takes 2048 frames at a time gets that much more, and no gap either", () => {
    const { queue, arrivals } = play({ seconds: 70, takes: 2048 });
    expect(queue.stats().underruns).toBe(0);
    // What it takes at once, a packet, and a fifth of the two as room.
    expect(most(between(arrivals, 55, 70))).toBeLessThan(((2048 / RATE) * 1000 + PACKET_MS) * 1.2 + 6);
    expect(least(between(arrivals, 55, 70))).toBeGreaterThan(7);
  });

  test("a browser that does not say how much it takes at a time is found out by one gap at the start", () => {
    const { queue, arrivals } = play({ seconds: 60, takes: 2048, queue: new PlayoutQueue(RATE) });
    expect(queue.stats().underruns).toBe(1);
    expect(least(between(arrivals, 1, 60))).toBeGreaterThan(2);
  });

  test("a packet that comes too late is heard once, and one as late within its memory is not heard", () => {
    const late = (sentMs) => (sentMs === 30000 || sentMs === 45000 ? 30 : 0);
    const { queue, arrivals } = play({ seconds: 140, lateMs: late });
    expect(queue.stats().underruns).toBe(1);
    // The room it needed is kept for a while, and given back when no packet has needed it for that long.
    expect(least(between(arrivals, 46, 50))).toBeGreaterThan(25);
    expect(most(between(arrivals, 130, 140))).toBeLessThan(12);
  });

  test("a packet that is late again and again keeps its room for longer each time", () => {
    const { queue } = play({ seconds: 400, lateMs: (sentMs) => (sentMs > 0 && sentMs % 35000 === 0 ? 30 : 0) });
    // Late every 35 s: heard while that is remembered for 10 s and for 20 s, and no more once it is remembered for 40 s.
    expect(queue.stats().underruns).toBe(2);
    expect(queue.stats().memoryS).toBe(40);
  });

  test("a link that falls 8 ms further behind with every packet is heard a few times, not once for every packet", () => {
    // Ten packets, each 8 ms later than the one before; then the link has caught up.
    const late = (sentMs) => (sentMs >= 20000 && sentMs < 20100 ? ((sentMs - 20000) / 10 + 1) * 8 : 0);
    const { queue, arrivals } = play({ seconds: 130, lateMs: late });
    expect(queue.stats().underruns).toBeLessThanOrEqual(4);
    expect(queue.stats().memoryS).toBe(20);
    // The room that took is kept while it is remembered, and then given back half at a time.
    const kept = most(between(arrivals, 30, 40));
    expect(most(between(arrivals, 45, 60))).toBeLessThan(kept * 0.7);
    expect(most(between(arrivals, 120, 130))).toBeLessThan(15);
  });

  test("sound that piled up while the link stood still is skipped, not played late", () => {
    // Everything sent from second 20.0 to second 20.4 arrives together at 20.4.
    const { queue, arrivals } = play({ seconds: 30, lateMs: (sentMs) => (sentMs >= 20000 && sentMs < 20400 ? 20400 - sentMs : 0) });
    expect(queue.stats()).toMatchObject({ underruns: 0, pauses: 1 });
    expect(queue.stats().discardedFrames).toBeGreaterThan(0.3 * RATE);
    expect(most(between(arrivals, 21, 30))).toBeLessThan(most(between(arrivals, 15, 20)) + PACKET_MS + 5);
  });

  test("sound that piled up while the page stood still is skipped once, and what follows is played as it comes", () => {
    // The car's browser stops the page for seconds at a time, as when its owner looks at something else in the car: nothing is
    // taken and nothing is handed over, and then six seconds of packets come in one go.
    const { queue, played } = play({ seconds: 200, takes: 2048, pageStands: (nowMs) => nowMs >= 30000 && nowMs < 36400 });
    const skippedSeconds = queue.stats().discardedFrames / RATE;
    expect(skippedSeconds).toBeGreaterThan(6.2);
    expect(skippedSeconds).toBeLessThan(6.6);
    // From ten seconds after the page ran again: no sample is skipped, and none is played more than a little faster or slower.
    const after = played.slice(40 * RATE);
    const steps = [];
    for (let index = 1; index < after.length; index++) steps.push(after[index] - after[index - 1]);
    expect(most(steps)).toBeLessThan(1.03);
    expect(least(steps)).toBeGreaterThan(0.97);
    // And over the last two minutes sound is played as fast as it comes, not a hundredth slower to make room nobody needs.
    const tail = played.slice(-120 * RATE);
    expect((tail[tail.length - 1] - tail[0]) / (tail.length - 1)).toBeCloseTo(1, 3);
  });

  test("a pause in the PC's own sound is not taken for a late packet", () => {
    const { queue, arrivals } = play({ seconds: 40, pcIsSilent: (sentMs) => sentMs >= 20000 && sentMs < 22000 });
    expect(queue.stats()).toMatchObject({ underruns: 0, pauses: 1, discardedFrames: 0 });
    expect(most(between(arrivals, 22, 23))).toBeLessThan(15);
    expect(least(between(arrivals, 22, 40))).toBeGreaterThan(2);
  });

  test("a short pause in the PC's sound is told from a late packet by when the PC sent what follows", () => {
    const { queue } = play({ seconds: 40, pcIsSilent: (sentMs) => sentMs >= 20000 && sentMs < 20050 });
    expect(queue.stats()).toMatchObject({ underruns: 0, pauses: 1 });
  });

  test("a PC whose sound runs two parts in ten thousand fast or slow is followed without a gap or a skip", () => {
    for (const packetEveryMs of [9.998, 10.002]) {
      const { queue, arrivals } = play({ seconds: 120, packetEveryMs });
      expect(queue.stats()).toMatchObject({ underruns: 0, pauses: 0, discardedFrames: 0 });
      expect(most(between(arrivals, 60, 120))).toBeLessThan(15);
      expect(least(between(arrivals, 60, 120))).toBeGreaterThan(1);
    }
  });
});

describe("what is played", () => {
  test("every sample in its order, a little faster while the wait comes down and as it came after that", () => {
    const { played } = play({ seconds: 60 });
    const steps = [];
    for (let index = 1; index < played.length; index++) {
      if (played[index - 1] !== 0 && played[index] !== 0) steps.push(played[index] - played[index - 1]);
    }
    expect(least(steps)).toBeGreaterThanOrEqual(1);
    expect(most(steps)).toBeLessThan(1.03);
    // The last ten seconds are plain playing: whole samples, one after the other.
    const tail = played.slice(-10 * RATE);
    expect(tail.every((value, index) => index === 0 || value - tail[index - 1] === 1)).toBe(true);
    expect(tail.every(Number.isInteger)).toBe(true);
  });

  test("a little slower when a packet nearly came too late", () => {
    // After a minute the queue has come down to a few milliseconds; from then on every packet is 6 ms later than it expects.
    const { queue, played } = play({ seconds: 70, lateMs: (sentMs) => (sentMs >= 60000 ? 6 : 0) });
    expect(queue.stats().underruns).toBe(0);
    const steps = [];
    for (let index = 60 * RATE; index < 62 * RATE; index++) steps.push(played[index] - played[index - 1]);
    expect(least(steps)).toBeGreaterThan(0.97);
    expect(least(steps)).toBeLessThan(1);
  });
});
