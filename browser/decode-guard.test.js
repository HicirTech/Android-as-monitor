import { describe, expect, test } from "bun:test";
import { DecodeGuard } from "./decode-guard.js";

// The most frames a decoder may hold: 150 ms of them, and never fewer than 8.
const MOST_AT_60_HZ = 9;
const MOST_AT_240_HZ = 36;
const MOST_AT_30_HZ = 8;

describe("a decoder that falls behind", () => {
  test("may hold a short stretch of frames, which is more frames at a higher refresh rate", () => {
    for (const [hz, most] of [[60, MOST_AT_60_HZ], [240, MOST_AT_240_HZ], [30, MOST_AT_30_HZ]]) {
      expect(new DecodeGuard(hz).shouldStartOver(0, most)).toBe(false);
      expect(new DecodeGuard(hz).shouldStartOver(0, most + 1)).toBe(true);
    }
  });

  test("starts over when it holds more, and that is counted", () => {
    const guard = new DecodeGuard(60);
    expect(guard.shouldStartOver(0, 3)).toBe(false);
    expect(guard.startOvers).toBe(0);
    expect(guard.shouldStartOver(16, MOST_AT_60_HZ + 1)).toBe(true);
    expect(guard.startOvers).toBe(1);
  });

  test("starts over at most once a second, however far behind it is", () => {
    const guard = new DecodeGuard(60);
    expect(guard.shouldStartOver(5000, 500)).toBe(true);
    expect(guard.shouldStartOver(5016, 500)).toBe(false);
    expect(guard.shouldStartOver(5999, 500)).toBe(false);
    expect(guard.shouldStartOver(6000, 500)).toBe(true);
    expect(guard.startOvers).toBe(2);
  });

  test("is left alone once it has caught up", () => {
    const guard = new DecodeGuard(60);
    guard.shouldStartOver(0, 100);
    expect(guard.shouldStartOver(2000, 1)).toBe(false);
    expect(guard.startOvers).toBe(1);
  });
});

describe("a page that is not drawn", () => {
  const guard = new DecodeGuard(60);

  test("counts as drawing while its draw callback keeps running", () => {
    expect(guard.isDrawing(1000, 984)).toBe(true);
    expect(guard.isDrawing(1000, 800)).toBe(true);
  });

  test("counts as not drawing once the callback has stopped, as on a hidden page", () => {
    expect(guard.isDrawing(1000, 750)).toBe(false);
    expect(guard.isDrawing(60000, 1000)).toBe(false);
  });
});
