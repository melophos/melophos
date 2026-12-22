// where the next notes go as well as the screen: one MIDI output the player chooses. a hub paired over Bluetooth MIDI in
// the operating system appears here as an output and lights the notes it is sent. tested with a fake output only.
// the choice is saved by the output's id, so two hubs with the same name stay apart. it never goes by name: with one of
// two same-named hubs away, a name would pick the other and leave a light on the first for good
import { useId, useState, useSyncExternalStore, type ReactNode } from "react";
import { GUIDE_CHANNEL, type OutputPort } from "../../midi-connection";
import { midi, useMidiState } from "../runtime";
import { updateSettings, useSettings } from "../settings";

// the names of the outputs seen during this visit, so a chosen output that has gone away is still shown by its name
const seen = new Map<string, string>();

// the settings keep a choice of at most this many characters (settings.ts). an output with a longer id is chosen for
// this visit only: a shortened id would match no output
const SAVED_MAX = 120;
let visit: string | null = null;

// the words for each output. two with the same name get a number after it, in the order the browser lists them
function labelsOf(outputs: readonly OutputPort[]): Map<string, string> {
  const labels = new Map<string, string>();
  for (const o of outputs) {
    const same = outputs.filter((p) => p.name === o.name);
    labels.set(o.id, same.length > 1 ? `${o.name} (${same.indexOf(o) + 1})` : o.name);
  }
  return labels;
}

export function GuideOutput(): ReactNode {
  const state = useMidiState();
  const settings = useSettings();
  const [, redraw] = useState(0);
  const visitNote = useId();
  const outputs = useSyncExternalStore(
    (l) => midi.subscribeOutputs(l),
    () => midi.outputs,
    () => midi.outputs,
  );
  for (const o of outputs) seen.set(o.id, o.name);
  const allowed = state.kind === "connected" || state.kind === "no-devices" || state.kind === "lost";
  const current = visit ?? settings.midiOutput;
  const chosen = outputs.find((o) => o.id === current);
  const missing = current !== "" && !chosen;
  const labels = labelsOf(outputs);

  const choose = (id: string): void => {
    // the connection takes the choice at once, since a saved choice equal to the one before changes no setting
    midi.guideTo = id || null;
    if (id.length > SAVED_MAX) {
      visit = id;
    } else {
      visit = null;
      updateSettings({ midiOutput: id });
    }
    redraw((n) => n + 1);
  };

  return (
    <section className="panel" aria-labelledby="guide-out" data-testid="guide-output">
      <h2 id="guide-out">Send guide notes to a MIDI output</h2>
      <p>
        While you practise, the next notes can also go to a MIDI output. A hub paired over Bluetooth MIDI lights them, all in the same colour whichever hand they are for. Other devices get the right hand on channel {GUIDE_CHANNEL.right + 1} and the left hand on channel {GUIDE_CHANNEL.left + 1}. A piano or synth chosen here plays the guide notes out loud. Only note on, note off and all notes off are sent.
      </p>
      <p>A hub only takes notes from a computer it has accepted. To pair one:</p>
      <ol data-testid="guide-pairing">
        <li>
          Connect the hub to this computer with its USB cable. The Studio cannot send the two commands below. A serial terminal cannot open the hub&apos;s port while the Studio has it open, so first press Disconnect under Instrument profiles on a hub.
        </li>
        <li>
          From a serial terminal at 115200 baud, send <code>ble pair</code> to the hub. It then waits two minutes for a computer.
        </li>
        <li>
          On a Mac, open Audio MIDI Setup, choose Window, then Show MIDI Studio, press the Bluetooth button and connect the hub. On Windows, pair the hub in Settings under Bluetooth and devices.
        </li>
        <li>
          Send <code>ble accept</code> to the hub before the two minutes are up.
        </li>
      </ol>
      {!allowed ? (
        <p className="muted">Connect a keyboard above first. The same permission lets the Studio see your MIDI outputs.</p>
      ) : outputs.length === 0 && !missing ? (
        <p>No MIDI output was found. A hub appears here once it is connected over Bluetooth MIDI, in Audio MIDI Setup on a Mac or in the Bluetooth settings on Windows.</p>
      ) : (
        <>
          <label className="stack-label">
            <span className="field-label">Send guide notes to</span>
            <select value={current} onChange={(e) => choose(e.target.value)} data-testid="midi-output" aria-describedby={visit === null ? undefined : visitNote}>
              <option value="">Nowhere</option>
              {outputs.map((o) => (
                <option key={o.id} value={o.id}>
                  {labels.get(o.id)}
                </option>
              ))}
              {missing ? <option value={current}>{`${seen.get(current) ?? "The output you chose before"} (not connected now)`}</option> : null}
            </select>
          </label>
          {visit === null ? null : (
            <p id={visitNote} data-testid="midi-output-visit">
              This output&apos;s id is too long for the Studio to save, so it gets the guide notes only until you close or reload this page.
            </p>
          )}
        </>
      )}
      <p className="muted">Tested with a simulated output. It has not run with a real hub.</p>
    </section>
  );
}
