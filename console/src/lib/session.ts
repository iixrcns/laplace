import { ApiClient } from './api';

/** Access token kept in module memory only (never localStorage). */
let accessToken: string | null = null;
const listeners = new Set<() => void>();
const logoutListeners = new Set<() => void>();

export const getToken = () => accessToken;
export function setToken(t: string | null) {
  accessToken = t;
  listeners.forEach((l) => l());
}
export const onTokenChange = (l: () => void) => {
  listeners.add(l);
  return () => void listeners.delete(l);
};
export const onForcedLogout = (l: () => void) => {
  logoutListeners.add(l);
  return () => void logoutListeners.delete(l);
};

export const api = new ApiClient({
  getToken,
  setToken,
  onLogout: () => logoutListeners.forEach((l) => l()),
});
