// the instrument profiles stored on a hub, over its USB cable: list them, choose the active one, add one from a file and
// remove one. a profile file is checked here by a copy of the hub's own reader before it is sent, so a refusal is
// explained in the same words either way. the browser asks which port to use only when the button is pressed.
// built from firmware/docs/profiles.md and tested with a fake port. it has not run with a real hub.
import { useEffect, useRef, useState, type ReactNode } from "react";
import { ProfileClient, checkProfile, type HubReply, type ProfileRow } from "../../hub-profiles";
import { GONE, openHub, serialHost } from "../../serial-transport";
import { Confirm, Icon } from "../ui";

export function HubProfiles(): ReactNode {
  const serial = serialHost();
  const client = useRef<ProfileClient | null>(null);
  const [connected, setConnected] = useState(false);
  const [busy, setBusy] = useState(false);
  const [rows, setRows] = useState<ProfileRow[] | null>(null);
  const [active, setActive] = useState("");
  const [message, setMessage] = useState<{ text: string; problem: boolean } | null>(null);
  const [file, setFile] = useState<{ name: string; text: string } | null>(null);
  const input = useRef<HTMLInputElement>(null);
  const heading = useRef<HTMLHeadingElement>(null);
  const connectButton = useRef<HTMLButtonElement>(null);
  const mounted = useRef(true);

  useEffect(() => {
    mounted.current = true;
    return () => {
      mounted.current = false;
      void client.current?.close();
      client.current = null;
    };
  }, []);

  const say = (text: string, problem = false): void => setMessage({ text, problem });

  // Use and Send hide their own button when they work and Remove takes its row away, which would leave focus on the
  // page itself. focus goes to the list's heading instead (or to Connect when the hub went away), once any dialog closed
  const settle = (): void => {
    requestAnimationFrame(() => {
      const at = document.activeElement;
      if (at && at !== document.body) return;
      (heading.current ?? connectButton.current)?.focus();
    });
  };

  // the port went away: back to the Connect button, as nothing more can be sent
  const lost = (): void => {
    client.current = null;
    setConnected(false);
    setRows(null);
    setFile(null);
    say(GONE, true);
    settle();
  };

  const failed = (r: HubReply<unknown>): void => {
    if (r.ok) return;
    if (r.gone) lost();
    else say(r.message, true);
  };

  const refresh = async (c: ProfileClient): Promise<boolean> => {
    const r = await c.list();
    if (!r.ok) {
      failed(r);
      return false;
    }
    setRows(r.value.profiles);
    setActive(r.value.active);
    return true;
  };

  const work = async (job: (c: ProfileClient) => Promise<void>): Promise<void> => {
    const c = client.current;
    if (!c) return;
    setBusy(true);
    try {
      await job(c);
    } finally {
      setBusy(false);
      settle();
    }
  };

  const connect = async (): Promise<void> => {
    if (!serial) return;
    setBusy(true);
    const opened = await openHub(serial);
    // the panel may have gone while the browser asked for a port or opened it. a port that opened is then closed, so it
    // is not left locked for the next page or program
    if (!mounted.current) {
      if (opened.ok) void opened.transport.close();
      return;
    }
    if (!opened.ok) {
      setBusy(false);
      return say(opened.message, true);
    }
    const c = new ProfileClient(opened.transport);
    client.current = c;
    opened.transport.onGone(() => {
      if (mounted.current && client.current === c) lost();
    });
    setConnected(true);
    if (await refresh(c)) say("Connected to the hub.");
    setBusy(false);
  };

  const disconnect = async (): Promise<void> => {
    await client.current?.close();
    client.current = null;
    setConnected(false);
    setRows(null);
    setFile(null);
    say("Disconnected from the hub.");
    settle();
  };

  const checked = file ? checkProfile(file.text) : null;

  return (
    <section className="panel" aria-labelledby="hub-profiles" data-testid="hub-profiles">
      <h2 id="hub-profiles">Instrument profiles on a hub</h2>
      <p>A hub keeps up to eight instrument profiles, so changing instrument is a setting. Connect the hub to this computer with its USB cable to see and change them.</p>
      {!serial ? (
        <p className="note" data-testid="hub-profiles-unsupported">
          <Icon name="info" /> This browser cannot reach a hub over USB. Chrome and Edge on a computer can, from an address that starts with https or from localhost. Without a hub connected the Studio uses the 88-key keyboard.
        </p>
      ) : !connected ? (
        <>
          <p>Pressing the button makes your browser ask which port to use. The Studio only sends the profile commands described here and reads the hub&apos;s answers.</p>
          <button ref={connectButton} type="button" onClick={() => void connect()} disabled={busy} data-testid="hub-connect">
            <Icon name="usb" />
            Connect a hub by USB
          </button>
        </>
      ) : (
        <>
          <h3 ref={heading} tabIndex={-1} data-testid="hub-profile-heading">
            Profiles on the hub
          </h3>
          {rows ? (
            <p data-testid="hub-profile-active">
              {/* the hub reports "" when no stored profile is active: it then plays with its built-in keyboard */}
              Active profile: {active === "" ? "none chosen. The hub uses its built-in 88-key keyboard" : (rows.find((r) => r.id === active)?.name ?? active)}.
            </p>
          ) : null}
          {rows && rows.length > 0 ? (
            <ul className="rows" data-testid="hub-profile-list">
              {rows.map((p) => (
                <li key={p.id} data-active={p.id === active ? "true" : "false"}>
                  <div className="row">
                    <span className="row-main">
                      <span className="row-title">
                        {p.id === active ? <Icon name="tick" /> : null}
                        {p.name}
                      </span>
                      <span className="muted">
                        {p.id}
                        {p.id === active ? ". Active now" : ""}
                      </span>
                    </span>
                    {p.id === active ? null : (
                      <button
                        type="button"
                        disabled={busy}
                        onClick={() =>
                          void work(async (c) => {
                            const r = await c.switchTo(p.id);
                            if (!r.ok) return failed(r);
                            setActive(r.value);
                            say(`The hub now uses ${p.name}.`);
                          })
                        }
                      >
                        Use {p.name}
                      </button>
                    )}
                    <Confirm
                      trigger={`Remove ${p.name}`}
                      confirm="Yes, remove this profile"
                      what={`This deletes ${p.name} from the hub.${p.id === active ? " It is the active profile, so the hub goes back to its built-in 88-key keyboard." : ""} A copy of the file on your computer is not touched.`}
                      onConfirm={() =>
                        work(async (c) => {
                          const r = await c.remove(p.id);
                          if (!r.ok) return failed(r);
                          say(`Removed ${p.name} from the hub.`);
                          await refresh(c);
                        })
                      }
                    />
                  </div>
                </li>
              ))}
            </ul>
          ) : rows ? (
            <p data-testid="hub-profile-empty">The hub has no stored profiles.</p>
          ) : null}
          <h3>Add a profile from a file</h3>
          <p>Choose a profile file, such as one from the project&apos;s profiles folder. It is checked here first and is only sent when the hub would accept it.</p>
          <input
            ref={input}
            type="file"
            accept=".json,application/json"
            hidden
            tabIndex={-1}
            data-testid="hub-profile-file"
            onChange={async (e) => {
              const f = e.target.files?.[0];
              e.target.value = "";
              if (!f) return;
              if (f.size > 64 * 1024) return say("That file is far larger than any profile. Choose a profile file.", true);
              setFile({ name: f.name, text: await f.text() });
              setMessage(null);
            }}
          />
          <div className="actions">
            <button type="button" onClick={() => input.current?.click()} disabled={busy}>
              <Icon name="upload" />
              Choose a profile file
            </button>
            {checked?.ok ? (
              <button
                type="button"
                className="button-primary"
                disabled={busy}
                data-testid="hub-profile-send"
                onClick={() =>
                  void work(async (c) => {
                    const r = await c.put(file!.text);
                    if (!r.ok) return failed(r);
                    setFile(null);
                    say(`The hub stored ${checked.profile.name}. Choose Use to make it the active profile.`);
                    await refresh(c);
                  })
                }
              >
                Send {checked.profile.name} to the hub
              </button>
            ) : null}
            <button type="button" onClick={() => void disconnect()} disabled={busy}>
              Disconnect
            </button>
          </div>
          {checked?.ok && checked.rounded ? (
            <p data-testid="hub-profile-rounded">
              <Icon name="info" /> Numbers in this file with more than six decimal places are sent rounded to six, as the hub reads no more.
            </p>
          ) : null}
          {file && checked && !checked.ok ? (
            <p className="state-line" data-kind="problem" role="alert" data-testid="hub-profile-refused">
              <Icon name="warning" />
              <span>
                {file.name} cannot be used: {checked.message}. Nothing was sent to the hub.
              </span>
            </p>
          ) : null}
        </>
      )}
      <p role="status" data-testid="hub-profiles-message" data-kind={message?.problem ? "problem" : "ok"}>
        {message ? (
          <>
            {message.problem ? <Icon name="warning" /> : null} {message.text}
          </>
        ) : null}
      </p>
      <p className="muted">Built from the hub&apos;s documents and tested with a simulated hub. It has not run with a real hub.</p>
    </section>
  );
}
