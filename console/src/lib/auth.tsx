import { createContext, useCallback, useContext, useEffect, useMemo, useState, type ReactNode } from 'react';
import { useQueryClient } from '@tanstack/react-query';
import { api, getToken, onForcedLogout, onTokenChange } from './session';
import { type Me, rolesInOrg, type OrgRole } from './roles';
import type { Org } from './types';

interface AuthState {
  ready: boolean;
  me: Me | null;
  token: string | null;
  orgs: Org[];
  orgId: string | null;
  setOrgId: (id: string) => void;
  roles: Set<OrgRole>;
  login: (email: string, password: string) => Promise<void>;
  logout: () => Promise<void>;
}

const Ctx = createContext<AuthState | null>(null);
const ORG_KEY = 'ldb.org';

export function AuthProvider({ children }: { children: ReactNode }) {
  const qc = useQueryClient();
  const [ready, setReady] = useState(false);
  const [me, setMe] = useState<Me | null>(null);
  const [orgs, setOrgs] = useState<Org[]>([]);
  const [orgId, setOrgIdState] = useState<string | null>(() => localStorage.getItem(ORG_KEY));
  const [token, setTokenState] = useState<string | null>(getToken());

  useEffect(() => onTokenChange(() => setTokenState(getToken())), []);

  const loadProfile = useCallback(async () => {
    const [m, o] = await Promise.all([api.get<Me>('/auth/me'), api.get<Org[]>('/orgs')]);
    setMe(m);
    setOrgs(o);
    setOrgIdState((cur) => {
      const pick = o.find((x) => x.id === cur)?.id ?? o[0]?.id ?? null;
      if (pick) localStorage.setItem(ORG_KEY, pick);
      return pick;
    });
  }, []);

  const clear = useCallback(() => {
    setMe(null);
    setOrgs([]);
    qc.clear();
  }, [qc]);

  // Restore the session from the httpOnly refresh cookie.
  useEffect(() => {
    let alive = true;
    (async () => {
      try {
        if (await api.refresh()) await loadProfile();
      } catch {
        /* not logged in */
      } finally {
        if (alive) setReady(true);
      }
    })();
    return () => {
      alive = false;
    };
  }, [loadProfile]);

  useEffect(() => onForcedLogout(clear), [clear]);

  const login = useCallback(
    async (email: string, password: string) => {
      await api.login(email, password);
      await loadProfile();
    },
    [loadProfile],
  );
  const logout = useCallback(async () => {
    await api.logout().catch(() => undefined);
    clear();
  }, [clear]);
  const setOrgId = useCallback((id: string) => {
    localStorage.setItem(ORG_KEY, id);
    setOrgIdState(id);
  }, []);

  const value = useMemo<AuthState>(
    () => ({ ready, me, token, orgs, orgId, setOrgId, roles: rolesInOrg(me, orgId), login, logout }),
    [ready, me, token, orgs, orgId, setOrgId, login, logout],
  );
  return <Ctx.Provider value={value}>{children}</Ctx.Provider>;
}

export function useAuth(): AuthState {
  const v = useContext(Ctx);
  if (!v) throw new Error('AuthProvider missing');
  return v;
}
