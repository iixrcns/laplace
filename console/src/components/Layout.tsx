import { Navigate, NavLink, Outlet, useLocation } from 'react-router-dom';
import { useAuth } from '../lib/auth';
import { pathAllowed, visibleNav } from '../lib/roles';
import { t } from '../i18n/en';

export function Layout() {
  const { me, orgs, orgId, setOrgId, logout, roles } = useAuth();
  const nav = visibleNav(me, orgId);
  const { pathname } = useLocation();
  // After switching user or org the URL may point to a screen this role can't open.
  // Go to the role's first screen, a bare 403 from the server helps nobody.
  const redirect = nav.length > 0 && pathname !== '/' && !pathAllowed(me, orgId, pathname) ? nav[0].to : null;
  const roleNames: string[] = [...[...roles].map((r): string => t.roles[r]), ...(me?.isAdmin ? [t.roles.ADMIN] : [])];
  return (
    <div className="shell">
      <aside className="sidebar">
        <div className="brand">LaplaceDB</div>
        <label className="org-switch">
          <span>{t.nav.org}</span>
          <select aria-label={t.nav.org} value={orgId ?? ''} onChange={(e) => setOrgId(e.target.value)}>
            {orgs.length === 0 && <option value="">{t.nav.noOrg}</option>}
            {orgs.map((o) => (
              <option key={o.id} value={o.id}>
                {o.name}
              </option>
            ))}
          </select>
        </label>
        <nav aria-label="Main">
          {nav.map((i) => (
            <NavLink key={i.to} to={i.to} className={({ isActive }) => (isActive ? 'active' : '')}>
              {t.nav[i.label]}
            </NavLink>
          ))}
        </nav>
        <div className="sidebar-foot">
          <div className="muted small">{me?.email}</div>
          <div className="muted small">{roleNames.join(', ')}</div>
          <button onClick={() => void logout()}>{t.nav.logout}</button>
        </div>
      </aside>
      <main className="content">
        {nav.length === 0 && <p className="alert">{t.nav.noAccess}</p>}
        {redirect ? <Navigate to={redirect} replace /> : <Outlet />}
      </main>
    </div>
  );
}
