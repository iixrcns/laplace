import { Inject, Injectable, UnauthorizedException } from '@nestjs/common';
import { JwtService } from '@nestjs/jwt';
import * as argon2 from 'argon2';
import { APP_CONFIG, type AppConfig } from '../config';
import { PrismaService } from '../prisma/prisma.service';
import { generateRefreshToken, hashToken } from '../common/hash';
import { AuditService } from '../audit/audit.service';

export interface Tokens {
  accessToken: string;
  refreshToken: string;
  refreshExpiresAt: Date;
}

// Compared against when the e-mail is unknown, so the response time doesn't give that away.
let dummyHash: Promise<string> | undefined;

@Injectable()
export class AuthService {
  constructor(
    private readonly prisma: PrismaService,
    private readonly jwt: JwtService,
    private readonly audit: AuditService,
    @Inject(APP_CONFIG) private readonly cfg: AppConfig,
  ) {}

  hashPassword(password: string) {
    return argon2.hash(password, { type: argon2.argon2id });
  }

  async login(email: string, password: string): Promise<Tokens & { user: { id: string; email: string; isAdmin: boolean } }> {
    const user = await this.prisma.user.findUnique({ where: { email: email.trim().toLowerCase() } });
    dummyHash ??= argon2.hash('dummy-password', { type: argon2.argon2id });
    const ok = await argon2.verify(user?.passwordHash ?? (await dummyHash), password).catch(() => false);
    if (!user || !ok || user.blockedAt) {
      await this.audit.append({ action: 'LOGIN_FAILED', payload: { email: email.trim().toLowerCase() } });
      throw new UnauthorizedException('invalid credentials');
    }
    await this.audit.append({ action: 'LOGIN', actorId: user.id });
    const tokens = await this.issue(user.id, user.email, user.isAdmin);
    return { ...tokens, user: { id: user.id, email: user.email, isAdmin: user.isAdmin } };
  }

  private async issue(userId: string, email: string, isAdmin: boolean): Promise<Tokens> {
    const accessToken = await this.jwt.signAsync({ sub: userId, email, adm: isAdmin });
    const refreshToken = generateRefreshToken();
    const refreshExpiresAt = new Date(Date.now() + this.cfg.refreshTtlDays * 86_400_000);
    await this.prisma.refreshToken.create({ data: { userId, hash: hashToken(refreshToken), expiresAt: refreshExpiresAt } });
    return { accessToken, refreshToken, refreshExpiresAt };
  }

  /**
   * Swaps the refresh token for a new one and revokes the old one in the same step. If somebody
   * shows up with an already revoked token, it was stolen or replayed, so we revoke all of that
   * user's refresh tokens.
   */
  async refresh(presented: string | undefined): Promise<Tokens> {
    if (!presented) throw new UnauthorizedException('no refresh token');
    const hash = hashToken(presented);
    const row = await this.prisma.refreshToken.findUnique({ where: { hash }, include: { user: true } });
    if (!row) throw new UnauthorizedException('invalid refresh token');
    if (row.revokedAt) {
      await this.revokeAll(row.userId);
      await this.audit.append({ action: 'REFRESH_REUSE_DETECTED', actorId: row.userId });
      throw new UnauthorizedException('refresh token reuse detected');
    }
    if (row.expiresAt <= new Date() || row.user.blockedAt) throw new UnauthorizedException('refresh token expired');
    // compare-and-set: only one concurrent request wins
    const res = await this.prisma.refreshToken.updateMany({ where: { id: row.id, revokedAt: null }, data: { revokedAt: new Date() } });
    if (res.count !== 1) {
      await this.revokeAll(row.userId);
      throw new UnauthorizedException('refresh token reuse detected');
    }
    return this.issue(row.userId, row.user.email, row.user.isAdmin);
  }

  async logout(presented: string | undefined) {
    if (!presented) return;
    await this.prisma.refreshToken.updateMany({ where: { hash: hashToken(presented), revokedAt: null }, data: { revokedAt: new Date() } });
  }

  revokeAll(userId: string) {
    return this.prisma.refreshToken.updateMany({ where: { userId, revokedAt: null }, data: { revokedAt: new Date() } });
  }
}
