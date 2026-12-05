// Login with Supabase Auth (email + password). No library: plain fetch calls
// to the Auth REST API. The session is kept in localStorage so people stay
// signed in on their own device, and the access token is refreshed before it
// expires. Accounts are created by an admin in the Supabase dashboard (public
// sign-up is turned off), so there is no "create account" form here.
import { SUPABASE_URL, SUPABASE_KEY } from './config.js';

const STORE = 'autometers.session';
const base = () => `${SUPABASE_URL.replace(/\/+$/, '')}/auth/v1`;

let session = null;
try { session = JSON.parse(localStorage.getItem(STORE)); } catch { session = null; }

const listeners = new Set();
export const onChange = (fn) => listeners.add(fn);

function save(s) {
  session = s && s.access_token ? {
    access_token: s.access_token,
    refresh_token: s.refresh_token,
    expires_at: s.expires_at || Math.floor(Date.now() / 1000) + Number(s.expires_in || 3600),
    email: s.user?.email || s.email || session?.email || '',
  } : null;
  if (session) localStorage.setItem(STORE, JSON.stringify(session));
  else localStorage.removeItem(STORE);
  listeners.forEach((fn) => fn(session));
}

async function call(path, { method = 'POST', body, token } = {}) {
  const headers = { apikey: SUPABASE_KEY, 'Content-Type': 'application/json' };
  if (token) headers.Authorization = `Bearer ${token}`;
  const res = await fetch(`${base()}${path}`, { method, headers, body: body ? JSON.stringify(body) : undefined });
  let data = null;
  try { data = await res.json(); } catch { /* empty body */ }
  if (!res.ok) {
    const msg = data?.msg || data?.error_description || data?.message || data?.error || `HTTP ${res.status}`;
    const err = new Error(msg);
    err.status = res.status;
    throw err;
  }
  return data;
}

export const isSignedIn = () => Boolean(session);
export const email = () => session?.email || '';

export async function signIn(emailAddr, password) {
  save(await call('/token?grant_type=password', { body: { email: emailAddr, password } }));
}

export async function signOut() {
  const token = session?.access_token;
  save(null);
  if (token) { try { await call('/logout', { token }); } catch { /* already gone */ } }
}

// Sends a "reset your password" e-mail. The link brings the person back to
// this page, which then asks for the new password (see takeLinkSession).
export const sendReset = (emailAddr) =>
  call('/recover', { body: { email: emailAddr, redirect_to: location.origin + location.pathname } });

export async function setPassword(password) {
  await call('/user', { method: 'PUT', token: await accessToken(), body: { password } });
}

let refreshing = null;
async function refresh() {
  if (!session?.refresh_token) throw Object.assign(new Error('Not signed in'), { status: 401 });
  refreshing ||= call('/token?grant_type=refresh_token', { body: { refresh_token: session.refresh_token } })
    .then(save)
    .catch((err) => { if (err.status && err.status < 500) save(null); throw err; })
    .finally(() => { refreshing = null; });
  return refreshing;
}

// A valid access token, refreshed when it expires within a minute.
export async function accessToken() {
  if (!session) throw Object.assign(new Error('Not signed in'), { status: 401 });
  if (session.expires_at - 60 < Date.now() / 1000) await refresh();
  return session.access_token;
}

// Called when the API says the token is no longer accepted.
export const expire = () => save(null);

// Invite and password-reset e-mails come back with the session in the URL
// (#access_token=...&type=invite|recovery). Store it, clean the URL and
// return the link type so the page can ask for a new password.
export function takeLinkSession() {
  const h = new URLSearchParams(location.hash.slice(1));
  if (h.get('error_description')) {
    history.replaceState(null, '', location.pathname + location.search);
    return { error: h.get('error_description') };
  }
  if (!h.get('access_token')) return null;
  save({
    access_token: h.get('access_token'),
    refresh_token: h.get('refresh_token'),
    expires_at: Number(h.get('expires_at')) || undefined,
    expires_in: h.get('expires_in'),
    email: emailFromJwt(h.get('access_token')),
  });
  history.replaceState(null, '', location.pathname + location.search);
  return { type: h.get('type') };
}

function emailFromJwt(jwt) {
  try {
    const p = jwt.split('.')[1].replace(/-/g, '+').replace(/_/g, '/');
    return JSON.parse(atob(p)).email || '';
  } catch { return ''; }
}
