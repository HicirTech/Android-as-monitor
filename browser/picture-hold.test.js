import { describe, expect, test } from "bun:test";
import { PictureHold } from "./picture-hold.js";

const PERIOD = 1000 / 60;
// While the hold changes, the picture plays at most 2 % faster or slower than real time.
const BEND = 0.02;
// Room for the rounding of sums of fractions of a millisecond.
const ROUNDING_MS = 1e-9;

// Frames arrive at the given times and each is taken out of the hold the moment it is due; `before(id)` may change the hold just
// before a frame arrives. Returns, for every frame, the hold it was given and when it was due, and the order frames were due in.
function play(hold, arrivals, before = () => {}) {
  const heldMs = [];
  const dueMs = [];
  const order = [];
  let next = 0;
  while (next < arrivals.length || hold.nextDueMs() !== null) {
    const nextDueMs = hold.nextDueMs();
    if (next < arrivals.length && (nextDueMs === null || arrivals[next] < nextDueMs)) {
      before(next);
      hold.add(next, arrivals[next]);
      heldMs.push(hold.heldMs);
      next++;
    } else {
      const due = hold.due(nextDueMs);
      // Nothing due at the time the hold named would keep this loop going for ever.
      expect(due.length).toBeGreaterThan(0);
      for (const id of due) {
        dueMs[id] = nextDueMs;
        order.push(id);
      }
    }
  }
  return { heldMs, dueMs, order };
}

const everyPeriod = (frames) => Array.from({ length: frames }, (_, i) => i * PERIOD);
const ids = (count) => Array.from({ length: count }, (_, i) => i);

// From one frame to the next the hold moves by at most BEND of the time between them, so frames fall due at most that much closer
// together or further apart than they arrived.
function expectGradual(heldMs, dueMs) {
  for (let id = 1; id < heldMs.length; id++) {
    expect(Math.abs(heldMs[id] - heldMs[id - 1])).toBeLessThanOrEqual(BEND * PERIOD + ROUNDING_MS);
    expect(Math.abs(dueMs[id] - dueMs[id - 1] - PERIOD)).toBeLessThanOrEqual(BEND * PERIOD + ROUNDING_MS);
  }
}

describe("holding the picture back", () => {
  test("without a hold every frame is due the moment it arrives, in order", () => {
    const arrivals = [0, 5, 5, 21, 38];
    const { dueMs, order } = play(new PictureHold(), arrivals);
    expect(dueMs).toEqual(arrivals);
    expect(order).toEqual(ids(arrivals.length));
  });

  test("with a hold of 250 ms a frame is due 250 ms after it arrived, and not a millisecond earlier", () => {
    const hold = new PictureHold();
    hold.jumpTo(250);
    hold.add("frame", 1000);
    expect(hold.heldMs).toBe(250);
    expect(hold.nextDueMs()).toBe(1250);
    expect(hold.due(1249)).toEqual([]);
    expect(hold.due(1250)).toEqual(["frame"]);
  });

  test("nothing comes next while nothing is held", () => {
    const hold = new PictureHold();
    expect(hold.nextDueMs()).toBe(null);
    hold.jumpTo(100);
    hold.add("frame", 0);
    expect(hold.due(100)).toEqual(["frame"]);
    expect(hold.nextDueMs()).toBe(null);
  });

  test("what is still held can be taken all at once, in order, and then nothing is held", () => {
    const hold = new PictureHold();
    hold.jumpTo(250);
    hold.add("first", 0);
    hold.add("second", PERIOD);
    expect(hold.drain()).toEqual(["first", "second"]);
    expect(hold.nextDueMs()).toBe(null);
    expect(hold.due(10000)).toEqual([]);
  });
});

describe("a hold that changes", () => {
  test("grows by at most 2 % of the time between frames, so the picture plays at most 2 % slower, until it is reached", () => {
    const hold = new PictureHold();
    const { heldMs, dueMs } = play(hold, everyPeriod(400), (id) => { if (id === 1) hold.follow(100); });
    expectGradual(heldMs, dueMs);
    expect(heldMs[200]).toBeLessThan(100);
    expect(heldMs[heldMs.length - 1]).toBe(100);
  });

  test("shrinks by at most 2 % of the time between frames, so the picture plays at most 2 % faster, until it is reached", () => {
    const hold = new PictureHold();
    hold.jumpTo(250);
    const { heldMs, dueMs } = play(hold, everyPeriod(800), (id) => { if (id === 1) hold.follow(50); });
    expectGradual(heldMs, dueMs);
    expect(heldMs[400]).toBeGreaterThan(50);
    expect(heldMs[heldMs.length - 1]).toBe(50);
  });

  test("shrunk at once keeps the frames in order: those that arrive next wait for the last one held", () => {
    const hold = new PictureHold();
    hold.jumpTo(250);
    const arrivals = everyPeriod(40);
    const { dueMs, order } = play(hold, arrivals, (id) => { if (id === 20) hold.jumpTo(30); });
    expect(order).toEqual(ids(40));
    expect(dueMs[19]).toBe(arrivals[19] + 250);
    expect(dueMs[20]).toBe(dueMs[19]);
    expect(dueMs[39]).toBe(arrivals[39] + 30);
  });

  test("of none at once leaves what is held to be taken out, and what arrives after that is due on arrival", () => {
    const hold = new PictureHold();
    hold.jumpTo(250);
    for (let id = 0; id < 15; id++) hold.add(id, 1000 + id * PERIOD);
    const nowMs = 1000 + 14 * PERIOD;
    hold.jumpTo(0);
    expect(hold.heldMs).toBe(0);
    expect(hold.due(nowMs)).toEqual([]);
    expect(hold.drain()).toEqual(ids(15));
    hold.add("next", nowMs + PERIOD);
    expect(hold.due(nowMs + PERIOD)).toEqual(["next"]);
  });
});
