import { ForbiddenException, Injectable } from '@nestjs/common';
import { Prisma } from '../generated/prisma/client';
import { PrismaService } from '../prisma/prisma.service';
import { type AuthUser } from '../common/decorators';
import { computeAuditHash, GENESIS_HASH, verifyChain, VerifyResult } from './audit-chain';
import { MetricsService } from '../metrics/metrics.service';

/** The number means nothing, it's just the pg_advisory_xact_lock key for audit inserts. */
export const AUDIT_LOCK_KEY = 0x4c444231n; // "LDB1"

export interface AuditFilter {
  from?: Date;
  to?: Date;
  actorId?: string;
  action?: string;
  datasetId?: string;
}

export interface AppendInput {
  action: string;
  actorId?: string | null;
  datasetId?: string | null;
  payload?: Record<string, unknown>;
}

@Injectable()
export class AuditService {
  constructor(
    private readonly prisma: PrismaService,
    private readonly metrics: MetricsService,
  ) {}

  /**
   * Appends one event at a time. Without the advisory lock two writers could link their events to
   * the same predecessor and break the chain.
   */
  async append(input: AppendInput, tx?: Prisma.TransactionClient) {
    const run = async (c: Prisma.TransactionClient) => {
      await c.$executeRaw`SELECT pg_advisory_xact_lock(${AUDIT_LOCK_KEY})`;
      const last = await c.auditEvent.findFirst({ orderBy: { id: 'desc' }, select: { hash: true } });
      const prevHash: Uint8Array<ArrayBuffer> = last ? last.hash : GENESIS_HASH;
      const ts = new Date();
      const e = {
        payload: toJson(input.payload ?? {}),
        ts,
        action: input.action,
        actorId: input.actorId ?? null,
        datasetId: input.datasetId ?? null,
      };
      const hash = computeAuditHash(prevHash, e);
      return c.auditEvent.create({
        data: {
          ts,
          action: e.action,
          actorId: e.actorId,
          datasetId: e.datasetId,
          payload: e.payload as Prisma.InputJsonValue,
          prevHash,
          hash,
        },
      });
    };
    const row = tx ? await run(tx) : await this.prisma.$transaction(run);
    this.metrics.auditEvents.inc({ action: input.action });
    return row;
  }

  /** Streams the whole chain in id order in batches and returns the first break. */
  async verify(batch = 1000): Promise<VerifyResult> {
    let cursor: bigint | undefined;
    let prev: Uint8Array = GENESIS_HASH;
    let checked = 0;
    for (;;) {
      const rows = await this.prisma.auditEvent.findMany({
        orderBy: { id: 'asc' },
        take: batch,
        ...(cursor !== undefined ? { where: { id: { gt: cursor } } } : {}),
      });
      if (rows.length === 0) break;
      const res = verifyChain(
        rows.map((r) => ({ id: r.id, ts: r.ts, action: r.action, actorId: r.actorId, datasetId: r.datasetId, payload: r.payload, prevHash: r.prevHash, hash: r.hash })),
        prev,
      );
      checked += res.checked;
      if (!res.ok) return { ok: false, checked, firstBrokenId: res.firstBrokenId, reason: res.reason };
      prev = res.lastHash;
      cursor = rows[rows.length - 1].id;
    }
    return { ok: true, checked, firstBrokenId: null };
  }

  private async scopeWhere(user: AuthUser, f: AuditFilter): Promise<Prisma.AuditEventWhereInput> {
    const where: Prisma.AuditEventWhereInput = {};
    if (f.from || f.to) where.ts = { ...(f.from ? { gte: f.from } : {}), ...(f.to ? { lte: f.to } : {}) };
    if (f.actorId) where.actorId = f.actorId;
    if (f.action) where.action = f.action;
    if (f.datasetId) where.datasetId = f.datasetId;
    if (!user.isAdmin) {
      // DPO sees only events about datasets of organizations where they are DPO
      const orgs = await this.prisma.membership.findMany({ where: { userId: user.id, role: 'DPO' }, select: { orgId: true } });
      if (orgs.length === 0) throw new ForbiddenException('audit access requires admin or DPO');
      const ds = await this.prisma.dataset.findMany({ where: { orgId: { in: orgs.map((o) => o.orgId) } }, select: { id: true } });
      const ids = ds.map((d) => d.id);
      if (f.datasetId && !ids.includes(f.datasetId)) throw new ForbiddenException();
      where.datasetId = f.datasetId ?? { in: ids };
    }
    return where;
  }

  async list(user: AuthUser, f: AuditFilter, limit = 100, before?: bigint) {
    const where = await this.scopeWhere(user, f);
    if (before !== undefined) where.id = { lt: before };
    const rows = await this.prisma.auditEvent.findMany({
      where,
      orderBy: { id: 'desc' },
      take: Math.min(limit, 1000),
      include: { actor: { select: { email: true } } },
    });
    // actorEmail is for display only. The hash covers actorId, because an e-mail can change
    return rows.map(({ actor, ...r }) => ({ ...r, actorEmail: actor?.email ?? null }));
  }

  async exportCsv(user: AuthUser, f: AuditFilter): Promise<string> {
    const where = await this.scopeWhere(user, f);
    const rows = await this.prisma.auditEvent.findMany({ where, orderBy: { id: 'asc' } });
    const header = ['id', 'ts', 'actor_id', 'action', 'dataset_id', 'payload', 'prev_hash', 'hash'];
    const lines = [header.join(',')];
    for (const r of rows) {
      lines.push(
        [r.id.toString(), r.ts.toISOString(), r.actorId ?? '', r.action, r.datasetId ?? '', JSON.stringify(r.payload),
          Buffer.from(r.prevHash).toString('hex'), Buffer.from(r.hash).toString('hex')].map(csvCell).join(','),
      );
    }
    return lines.join('\r\n') + '\r\n';
  }
}

/** Escapes CSV and defuses cells that a spreadsheet would run as a formula. */
export function csvCell(v: string): string {
  let s = v;
  if (/^[=+\-@\t\r]/.test(s)) s = "'" + s;
  return /[",\r\n]/.test(s) ? '"' + s.replace(/"/g, '""') + '"' : s;
}

/** BigInt -> string, Date -> ISO. The hash and the database must see the same payload. */
export function toJson(v: unknown): unknown {
  return JSON.parse(JSON.stringify(v, (_k, x) => (typeof x === 'bigint' ? x.toString() : x)));
}
