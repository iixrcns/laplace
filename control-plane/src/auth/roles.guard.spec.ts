import { jest } from '@jest/globals';
import { ExecutionContext, ForbiddenException } from '@nestjs/common';
import { Reflector } from '@nestjs/core';
import { ADMIN_ONLY, ROLES, SCOPE } from '../common/decorators';
import { RolesGuard } from './roles.guard';
import { RolesService } from './roles.service';

const UUID = '11111111-1111-4111-8111-111111111111';

function setup(meta: Record<string, unknown>, access: { roles: string[]; granted?: boolean }, target: any = { datasetId: UUID, orgId: 'org' }) {
  const reflector = { getAllAndOverride: (k: string) => meta[k] } as unknown as Reflector;
  const svc = {
    resolve: jest.fn().mockResolvedValue(target),
    access: jest.fn().mockResolvedValue({ roles: new Set(access.roles), granted: access.granted ?? false }),
  };
  const guard = new RolesGuard(reflector, svc as unknown as RolesService);
  const req: any = { user: { id: 'u', isAdmin: false }, params: { id: UUID }, body: {} };
  const ctx = { getType: () => 'http', getHandler: () => null, getClass: () => null, switchToHttp: () => ({ getRequest: () => req }) } as unknown as ExecutionContext;
  return { guard, ctx, req, svc };
}

describe('RolesGuard', () => {
  it('passes routes without metadata', async () => {
    const { guard, ctx } = setup({}, { roles: [] });
    await expect(guard.canActivate(ctx)).resolves.toBe(true);
  });

  it('allows a member with a required role and exposes caller roles', async () => {
    const { guard, ctx, req, svc } = setup({ [ROLES]: ['OWNER'] }, { roles: ['OWNER'] });
    await expect(guard.canActivate(ctx)).resolves.toBe(true);
    expect(svc.resolve).toHaveBeenCalledWith('dataset', UUID);
    expect(req.callerRoles.has('OWNER')).toBe(true);
  });

  it('denies a member lacking the role', async () => {
    const { guard, ctx } = setup({ [ROLES]: ['DPO'] }, { roles: ['OWNER', 'ANALYST'], granted: true });
    await expect(guard.canActivate(ctx)).rejects.toBeInstanceOf(ForbiddenException);
  });

  it('denies non-members and unknown datasets identically (403)', async () => {
    const a = setup({ [ROLES]: ['OWNER'] }, { roles: [] });
    await expect(a.guard.canActivate(a.ctx)).rejects.toBeInstanceOf(ForbiddenException);
    const s = setup({ [ROLES]: ['OWNER'] }, { roles: ['OWNER'] }, null);
    await expect(s.guard.canActivate(s.ctx)).rejects.toBeInstanceOf(ForbiddenException);
  });

  it('requires a dataset grant when the only matching role is ANALYST', async () => {
    const no = setup({ [ROLES]: ['ANALYST'] }, { roles: ['ANALYST'], granted: false });
    await expect(no.guard.canActivate(no.ctx)).rejects.toBeInstanceOf(ForbiddenException);
    const yes = setup({ [ROLES]: ['ANALYST'] }, { roles: ['ANALYST'], granted: true });
    await expect(yes.guard.canActivate(yes.ctx)).resolves.toBe(true);
  });

  it('does not need a grant when an OWNER/DPO role also matches', async () => {
    const s = setup({ [ROLES]: ['OWNER', 'ANALYST'] }, { roles: ['OWNER'], granted: false });
    await expect(s.guard.canActivate(s.ctx)).resolves.toBe(true);
  });

  it('global admin does not bypass dataset roles', async () => {
    const s = setup({ [ROLES]: ['OWNER'] }, { roles: [] });
    s.req.user.isAdmin = true;
    await expect(s.guard.canActivate(s.ctx)).rejects.toBeInstanceOf(ForbiddenException);
  });

  it('resolves table/approval scopes and body ids; rejects malformed ids', async () => {
    const t = setup({ [ROLES]: ['OWNER'], [SCOPE]: { from: 'table' } }, { roles: ['OWNER'] });
    await t.guard.canActivate(t.ctx);
    expect(t.svc.resolve).toHaveBeenCalledWith('table', UUID);
    const b = setup({ [ROLES]: ['OWNER'], [SCOPE]: { from: 'org', body: true } }, { roles: ['OWNER'] });
    b.req.body = { orgId: UUID };
    await b.guard.canActivate(b.ctx);
    expect(b.svc.resolve).toHaveBeenCalledWith('org', UUID);
    const bad = setup({ [ROLES]: ['OWNER'] }, { roles: ['OWNER'] });
    bad.req.params.id = "x' OR 1=1";
    await expect(bad.guard.canActivate(bad.ctx)).rejects.toBeInstanceOf(ForbiddenException);
  });

  it('AdminOnly checks the global flag', async () => {
    const s = setup({ [ADMIN_ONLY]: true }, { roles: [] });
    await expect(s.guard.canActivate(s.ctx)).rejects.toBeInstanceOf(ForbiddenException);
    s.req.user.isAdmin = true;
    await expect(s.guard.canActivate(s.ctx)).resolves.toBe(true);
  });
});
