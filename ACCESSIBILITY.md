# Accessibility

MELOPHOS started from a practical problem: with monocular vision, depth cues are weak and a full 88-key keyboard is wide to scan. The same choices that solve that help many other players, so accessibility shapes the hardware, the firmware and the Studio from the first revision. The full statement, covering vision, hearing, motor and cognitive needs and the Studio, is [docs/accessibility.md](docs/accessibility.md).

## In short

- Guidance lights sit on one flat line just above the keys, so finding a note never depends on judging depth.
- Colour is never the only signal. In the Studio every light also has a shape and a word and the colours are checked under simulated protanopia, deuteranopia and tritanopia. The hub gives every meaning a second signal in brightness or pattern. Alternative palettes and a low-brightness mode for the hub are planned, not built.
- A light sensitivity setting in the Studio keeps every light steady. Nothing flashes more than three times a second: the hub's output guard allows each light at most 3 large rises a second and a browser test checks the Studio at its fastest speed.
- The Studio shows timing feedback as text and has a beat indicator that is the visual twin of the metronome click, so nothing in it depends on hearing the instrument. A visual metronome on the hub's light bar is planned.
- Melody mode waits indefinitely and playback slows down without changing pitch, so there is no time pressure while learning.
- Every Studio control is reachable by keyboard and labelled for screen readers. Live regions announce the MIDI connection and the calibration result. On Devices the last key played is shown at once and read out only once the playing has paused for half a second, not while the keys follow each other faster than that. After each new pause it is read out again, even when it is the same key. A chord held down is named by its last key only. Motion respects `prefers-reduced-motion`.

## Documentation

Documentation in this repository and the published component repositories aims to:

- Use a real heading outline, so screen readers and the page outline can jump between sections.
- Use link text that says where the link goes, never "click here".
- Give images, diagrams and badges alt text. Write diagrams as Mermaid where possible, so their content is text.
- Show code, commands and output as text, never as screenshots.
- Never rely on colour alone: callouts carry a label such as Note, Tip or Warning.
- Use plain language, explaining a term where it first appears.

## Reporting a barrier

Accessibility is only as good as the people it is tested with. If a design choice does not work for you, open a [discussion](https://github.com/melophos/melophos/discussions) describing what did not work and what would. Accessibility problems are treated as bugs.
