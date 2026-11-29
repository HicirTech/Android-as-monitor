// Shows how long this device's own sound output takes, with neither the PC nor the link in it: the page flashes and clicks once
// a second, both asked for at the same moment. The flash can then be held back in steps. When flash and click come together,
// the time the flash is held back by is what sound takes from this page to the ear, less what the screen takes to show a change.

const PERIOD_MS = 1000;
const FLASH_MS = 80;
// The click is asked for this far ahead, so that it is on the audio clock before its time comes.
const LEAD_MS = 100;
const STEPS_MS = [-50, -10, 10, 50];
const CLICK_HZ = 1000;
const CLICK_SECONDS = 0.05;

// Runs until its Done button is tapped, then calls `done` with the time the flash was held back by at the end. It starts with the
// flash held back by `startMs`, so that a test run again starts from where the last one ended.
export function runSyncTest(audioContext, panel, done, startMs = 0) {
  let heldBackMs = startMs;
  const line = (className, text) => {
    const element = document.createElement("div");
    element.className = className;
    element.textContent = text;
    return element;
  };
  const button = (text, onTap) => {
    const element = document.createElement("button");
    element.textContent = text;
    element.addEventListener("click", (event) => {
      event.stopPropagation();
      onTap();
    });
    return element;
  };

  const held = line("held", "");
  const showHeld = () => { held.textContent = `${heldBackMs} ms`; };
  const steps = document.createElement("div");
  for (const step of STEPS_MS) {
    steps.append(button(`${step > 0 ? "+" : ""}${step}`, () => {
      heldBackMs = Math.max(0, heldBackMs + step);
      showHeld();
    }));
  }
  const says = `The browser itself says ${Math.round((audioContext.baseLatency || 0) * 1000)} + ${Math.round((audioContext.outputLatency || 0) * 1000)} ms.`;
  panel.replaceChildren(
    line("", "A flash and a click, once a second. Tap + until they come together. The flash is held back by"),
    held,
    steps,
    line("", `That is how long sound takes from this page to your ear. ${says}`),
    button("Done", stop),
  );
  showHeld();
  panel.hidden = false;

  const click = (atSeconds) => {
    const tone = audioContext.createOscillator();
    const level = audioContext.createGain();
    tone.frequency.value = CLICK_HZ;
    level.gain.setValueAtTime(0, atSeconds);
    level.gain.linearRampToValueAtTime(0.5, atSeconds + 0.002);
    level.gain.exponentialRampToValueAtTime(0.001, atSeconds + CLICK_SECONDS);
    tone.connect(level).connect(audioContext.destination);
    tone.start(atSeconds);
    tone.stop(atSeconds + CLICK_SECONDS + 0.01);
  };
  const timer = setInterval(() => {
    click(audioContext.currentTime + LEAD_MS / 1000);
    setTimeout(() => {
      panel.classList.add("flash");
      setTimeout(() => panel.classList.remove("flash"), FLASH_MS);
    }, LEAD_MS + heldBackMs);
  }, PERIOD_MS);

  function stop() {
    clearInterval(timer);
    panel.classList.remove("flash");
    panel.hidden = true;
    done(heldBackMs);
  }
}
