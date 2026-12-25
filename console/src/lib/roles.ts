import { t } from '../i18n/en';

export type OrgRole = 'OWNER' | 'ANALYST' | 'DPO';

export interface Membership {
  orgId: string;
  role: OrgRole;
}
export interface Me {
  id: string;
  email: string;
  isAdmin: boolean;
  memberships: Membership[];
}

export interface NavItem {
  to: string;
  label: keyof typeof t.nav;
  /** Visible for any of these roles in the selected org. */
  roles?: OrgRole[];
  /** Visible for the global admin. */
  admin?: boolean;
}

export const NAV_ITEMS: NavItem[] = [
  { to: '/datasets', label: 'datasets', roles: ['OWNER'] },
  { to: '/explore', label: 'available', roles: ['ANALYST'] },
  { to: '/console', label: 'console', roles: ['ANALYST'] },
  { to: '/history', label: 'history', roles: ['ANALYST'] },
  { to: '/tokens', label: 'tokens', roles: ['ANALYST'] },
  { to: '/approvals', label: 'approvals', roles: ['DPO'] },
  { to: '/audit', label: 'audit', roles: ['DPO'], admin: true },
  { to: '/admin/orgs', label: 'orgs', admin: true },
  { to: '/admin/users', label: 'users', admin: true },
  { to: '/admin/cluster', label: 'cluster', admin: true },
];

export function rolesInOrg(me: Me | null, orgId: string | null): Set<OrgRole> {
  if (!me || !orgId) return new Set();
  return new Set(me.memberships.filter((m) => m.orgId === orgId).map((m) => m.role));
}

/** Navigation entries the user may see in the selected org (admin entries need the global flag). */
export function visibleNav(me: Me | null, orgId: string | null): NavItem[] {
  if (!me) return [];
  const roles = rolesInOrg(me, orgId);
  return NAV_ITEMS.filter((i) => (i.admin && me.isAdmin) || (i.roles?.some((r) => roles.has(r)) ?? false));
}

/** True when `pathname` belongs to a screen the user may open (a nav entry or one of its sub-pages). */
export function pathAllowed(me: Me | null, orgId: string | null, pathname: string): boolean {
  return visibleNav(me, orgId).some((i) => pathname === i.to || pathname.startsWith(i.to + '/'));
}
