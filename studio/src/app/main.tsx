import "../styles/fonts/fonts.css";
import "../styles/tokens.css";
import "../styles/base.css";
import "../instrument/instrument.css";
import "./app.css";

import { createRoot } from "react-dom/client";
import { App } from "./App";
import { applySettings, getSettings } from "./settings";
import { register } from "./update";

applySettings(getSettings());
register();
// Spotify sends the browser back here with a state in the query. that module takes it out of the address at once
if (/[?&]state=/.test(location.search)) void import("./spotify").then((m) => m.takeReturn());
const root = document.getElementById("root");
if (root) createRoot(root).render(<App />);
