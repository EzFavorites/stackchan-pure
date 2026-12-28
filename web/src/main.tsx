import { render } from "solid-js/web";
import { App } from "./App";
import { getAuthToken } from "./auth";
import { refreshAuthStatus, setHasLocalToken } from "./store";
import "./styles.css";

// Seed the auth status row before the first paint: whether this browser
// already holds a bearer token, and whether the device has one configured.
setHasLocalToken(getAuthToken() !== "");
refreshAuthStatus();

const root = document.getElementById("root");
if (!root) throw new Error("missing #root element");
render(() => <App />, root);
