import { jest } from '@jest/globals';
import { UnauthorizedException } from '@nestjs/common';
import { JwtService } from '@nestjs/jwt';
import { AuthService } from './auth.service';
import { hashToken } from '../common/hash';
import { AppConfig } from '../config';

/** Minimal in-memory Prisma double for refresh_token / user. */
function fakePrisma() {
  const users = [{ id: 'u1', email: 'a@b.c', isAdmin: false, blockedAt: null as Date | null, passwordHash: '' }];
  const tokens: any[] = [];
  const key = (b: Uint8Array) => Buffer.from(b).toString('hex');
  return {
    users, tokens,
    user: { findUnique: async ({ where }: any) => users.find((u) => u.email === where.email || u.id === where.id) ?? null },
    refreshToken: {
      create: async ({ data }: any) => { const r = { id: `t${tokens.length}`, revokedAt: null, ...data }; tokens.push(r); return r; },
      findUnique: async ({ where }: any) => {
        const r = tokens.find((t) => key(t.hash) === key(where.hash));
        return r ? { ...r, user: users.find((u) => u.id === r.userId) } : null;
      },
      updateMany: async ({ where, data }: any) => {
        const m = tokens.filter((t) =>
          (where.id === undefined || t.id === where.id) && (where.userId === undefined || t.userId === where.userId) &&
          (where.hash === undefined || key(t.hash) === key(where.hash)) && (where.revokedAt !== null || t.revokedAt === null));
        m.forEach((t) => Object.assign(t, data));
        return { count: m.length };
      },
    },
  };
}

describe('AuthService refresh rotation', () => {
  const cfg = { refreshTtlDays: 7, jwtAccessSecret: 'x'.repeat(32), jwtAccessTtl: '15m' } as AppConfig;
  const audit = { append: jest.fn().mockResolvedValue({}) };
  let prisma: ReturnType<typeof fakePrisma>;
  let svc: AuthService;

  beforeEach(async () => {
    prisma = fakePrisma();
    svc = new AuthService(prisma as any, new JwtService({ secret: cfg.jwtAccessSecret, signOptions: { expiresIn: '15m' } }), audit as any, cfg);
    prisma.users[0].passwordHash = await svc.hashPassword('correct horse battery');
    audit.append.mockClear();
  });

  it('login uses argon2id and stores only the refresh token hash', async () => {
    expect(prisma.users[0].passwordHash.startsWith('$argon2id$')).toBe(true);
    const r = await svc.login('A@B.C', 'correct horse battery');
    expect(prisma.tokens).toHaveLength(1);
    expect(Buffer.from(prisma.tokens[0].hash)).toEqual(Buffer.from(hashToken(r.refreshToken)));
    expect(JSON.stringify(prisma.tokens)).not.toContain(r.refreshToken);
    expect(r.refreshExpiresAt.getTime() - Date.now()).toBeGreaterThan(6.9 * 86_400_000);
  });

  it('rejects wrong password, unknown user and blocked user', async () => {
    await expect(svc.login('a@b.c', 'nope')).rejects.toBeInstanceOf(UnauthorizedException);
    await expect(svc.login('x@b.c', 'correct horse battery')).rejects.toBeInstanceOf(UnauthorizedException);
    prisma.users[0].blockedAt = new Date();
    await expect(svc.login('a@b.c', 'correct horse battery')).rejects.toBeInstanceOf(UnauthorizedException);
  });

  it('refresh rotates: old token revoked, new token works', async () => {
    const l = await svc.login('a@b.c', 'correct horse battery');
    const r1 = await svc.refresh(l.refreshToken);
    expect(r1.refreshToken).not.toBe(l.refreshToken);
    expect(prisma.tokens[0].revokedAt).toBeInstanceOf(Date);
    const r2 = await svc.refresh(r1.refreshToken);
    expect(r2.accessToken).toBeTruthy();
  });

  it('reuse of a rotated token revokes the whole family', async () => {
    const l = await svc.login('a@b.c', 'correct horse battery');
    const r1 = await svc.refresh(l.refreshToken);
    await expect(svc.refresh(l.refreshToken)).rejects.toThrow(/reuse/);
    expect(prisma.tokens.every((t) => t.revokedAt)).toBe(true);
    await expect(svc.refresh(r1.refreshToken)).rejects.toBeInstanceOf(UnauthorizedException);
  });

  it('rejects missing, unknown, expired tokens and blocked users', async () => {
    await expect(svc.refresh(undefined)).rejects.toBeInstanceOf(UnauthorizedException);
    await expect(svc.refresh('nope')).rejects.toBeInstanceOf(UnauthorizedException);
    const l = await svc.login('a@b.c', 'correct horse battery');
    prisma.tokens[0].expiresAt = new Date(Date.now() - 1000);
    await expect(svc.refresh(l.refreshToken)).rejects.toBeInstanceOf(UnauthorizedException);
    const l2 = await svc.login('a@b.c', 'correct horse battery');
    prisma.users[0].blockedAt = new Date();
    await expect(svc.refresh(l2.refreshToken)).rejects.toBeInstanceOf(UnauthorizedException);
  });

  it('logout revokes so the token can no longer refresh', async () => {
    const l = await svc.login('a@b.c', 'correct horse battery');
    await svc.logout(l.refreshToken);
    await expect(svc.refresh(l.refreshToken)).rejects.toBeInstanceOf(UnauthorizedException);
  });

  it('concurrent refresh with the same token: only one wins', async () => {
    const l = await svc.login('a@b.c', 'correct horse battery');
    const res = await Promise.allSettled([svc.refresh(l.refreshToken), svc.refresh(l.refreshToken)]);
    expect(res.filter((r) => r.status === 'fulfilled').length).toBeLessThanOrEqual(1);
  });
});
