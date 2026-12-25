import { Injectable, NotFoundException } from '@nestjs/common';
import { PrismaService } from '../prisma/prisma.service';
import { generateApiToken, hashToken } from '../common/hash';
import { AuditService } from '../audit/audit.service';
import { EngineSyncService } from '../engine/engine-sync.service';

@Injectable()
export class TokensService {
  constructor(
    private readonly prisma: PrismaService,
    private readonly audit: AuditService,
    private readonly sync: EngineSyncService,
  ) {}

  async create(userId: string, name: string, expiresInDays: number) {
    const token = generateApiToken();
    const expiresAt = new Date(Date.now() + expiresInDays * 86_400_000);
    const row = await this.prisma.apiToken.create({ data: { userId, name, hash: hashToken(token), expiresAt } });
    await this.audit.append({ action: 'API_TOKEN_CREATED', actorId: userId, payload: { tokenId: row.id, name, expiresAt } });
    await this.sync.pushAuth();
    // plaintext is returned exactly once and never stored
    return { id: row.id, name, expiresAt, token };
  }

  list(userId: string) {
    return this.prisma.apiToken.findMany({
      where: { userId },
      select: { id: true, name: true, expiresAt: true, revokedAt: true, createdAt: true },
      orderBy: { createdAt: 'desc' },
    });
  }

  async revoke(userId: string, id: string) {
    const r = await this.prisma.apiToken.updateMany({ where: { id, userId, revokedAt: null }, data: { revokedAt: new Date() } });
    if (r.count === 0) throw new NotFoundException();
    await this.audit.append({ action: 'API_TOKEN_REVOKED', actorId: userId, payload: { tokenId: id } });
    await this.sync.pushAuth();
  }
}
