import { pathAllowed, visibleNav, type Me } from '../lib/roles';

const me = (isAdmin: boolean, memberships: Me['memberships']): Me => ({ id: 'u', email: 'u@x', isAdmin, memberships });
const paths = (m: Me, org: string | null) => visibleNav(m, org).map((i) => i.to);

describe('role-based navigation', () => {
  it('owner sees only dataset management', () => {
    expect(paths(me(false, [{ orgId: 'o1', role: 'OWNER' }]), 'o1')).toEqual(['/datasets']);
  });
  it('analyst sees datasets, console, history, tokens', () => {
    expect(paths(me(false, [{ orgId: 'o1', role: 'ANALYST' }]), 'o1')).toEqual(['/explore', '/console', '/history', '/tokens']);
  });
  it('dpo sees approvals and audit', () => {
    expect(paths(me(false, [{ orgId: 'o1', role: 'DPO' }]), 'o1')).toEqual(['/approvals', '/audit']);
  });
  it('roles are scoped to the selected organization', () => {
    const m = me(false, [{ orgId: 'o1', role: 'OWNER' }, { orgId: 'o2', role: 'DPO' }]);
    expect(paths(m, 'o1')).toEqual(['/datasets']);
    expect(paths(m, 'o2')).toEqual(['/approvals', '/audit']);
    expect(paths(m, 'o3')).toEqual([]);
    expect(paths(m, null)).toEqual([]);
  });
  it('multiple roles in one org combine', () => {
    const m = me(false, [{ orgId: 'o1', role: 'OWNER' }, { orgId: 'o1', role: 'ANALYST' }]);
    expect(paths(m, 'o1')).toEqual(['/datasets', '/explore', '/console', '/history', '/tokens']);
  });
  it('global admin sees admin screens and audit, but not dataset screens without roles', () => {
    expect(paths(me(true, []), null)).toEqual(['/audit', '/admin/orgs', '/admin/users', '/admin/cluster']);
  });
  it('non-admins never see admin screens', () => {
    const m = me(false, [{ orgId: 'o1', role: 'OWNER' }, { orgId: 'o1', role: 'ANALYST' }, { orgId: 'o1', role: 'DPO' }]);
    expect(paths(m, 'o1').some((p) => p.startsWith('/admin'))).toBe(false);
  });
  it('logged-out user sees nothing', () => {
    expect(visibleNav(null, 'o1')).toEqual([]);
  });
  it('pathAllowed accepts nav entries and their sub-pages only', () => {
    const owner = me(false, [{ orgId: 'o1', role: 'OWNER' }]);
    expect(pathAllowed(owner, 'o1', '/datasets')).toBe(true);
    expect(pathAllowed(owner, 'o1', '/datasets/123')).toBe(true);
    expect(pathAllowed(owner, 'o1', '/audit')).toBe(false);
    expect(pathAllowed(owner, 'o1', '/datasetsx')).toBe(false);
    expect(pathAllowed(me(true, []), null, '/datasets/123')).toBe(false);
    expect(pathAllowed(me(false, [{ orgId: 'o1', role: 'DPO' }]), 'o1', '/tokens')).toBe(false);
  });
});
