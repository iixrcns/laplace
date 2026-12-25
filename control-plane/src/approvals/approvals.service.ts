import { BadRequestException, ConflictException, ForbiddenException, Inject, Injectable, NotFoundException } from '@nestjs/common';
import { ApprovalStatus, Prisma } from '../generated/prisma/client';
import { PrismaService } from '../prisma/prisma.service';
import { ENGINE_CLIENT, type EngineClient } from '../engine/engine-client';
import { AuditService } from '../audit/audit.service';
import { NotificationsGateway } from '../notifications/notifications.gateway';
import { MetricsService } from '../metrics/metrics.service';
import { type AuthUser } from '../common/decorators';
import { APP_CONFIG, type AppConfig } from '../config';

@Injectable()
export class ApprovalsService {
  constructor(
    private readonly prisma: PrismaService,
    @Inject(ENGINE_CLIENT) private readonly engine: EngineClient,
    private readonly audit: AuditService,
    private readonly ws: NotificationsGateway,
    private readonly metrics: MetricsService,
    @Inject(APP_CONFIG) private readonly cfg: AppConfig,
  ) {}

  /** DPO: requests of datasets in their orgs; everyone: their own requests. */
  async list(user: AuthUser, status?: ApprovalStatus) {
    await this.expireOverdue();
    const dpoOrgs = (await this.prisma.membership.findMany({ where: { userId: user.id, role: 'DPO' }, select: { orgId: true } })).map((m) => m.orgId);
    return this.prisma.approvalRequest.findMany({
      where: {
        ...(status ? { status } : {}),
        OR: [{ analystId: user.id }, { dataset: { orgId: { in: dpoOrgs } } }],
      },
      include: { dataset: { select: { name: true } }, analyst: { select: { email: true } } },
      orderBy: { createdAt: 'desc' },
      take: 500,
    });
  }

  private expireOverdue() {
    return this.prisma.approvalRequest.updateMany({
      where: { status: { in: ['PENDING', 'APPROVED'] }, expiresAt: { lt: new Date() } },
      data: { status: 'EXPIRED' },
    });
  }

  /**
   * Creates the approval_request from an LDB03 response or an APPROVAL_REQUESTED event. Both can
   * bring the same request, so it's idempotent by the engine's approval id, and `fresh` is true only
   * for the caller that really inserted the row.
   * The sql hash is the engine's own string: we store its UTF-8 bytes and return it untouched in
   * GrantApproval.
   */
  async createFromEngine(p: { id: string; datasetId: string; analystId: string; sqlText: string; sqlHash: string; epsilonCostMicro: bigint; deltaCostPico: bigint }) {
    const existing = await this.prisma.approvalRequest.findUnique({ where: { id: p.id } });
    if (existing) return { row: existing, fresh: false };
    const ttl = this.cfg.approvalTtlHours * 3_600_000;
    let row;
    try {
      row = await this.prisma.approvalRequest.create({
        data: { ...p, sqlHash: new Uint8Array(Buffer.from(p.sqlHash, 'utf8')), expiresAt: new Date(Date.now() + ttl) },
      });
    } catch (err) {
      if (err instanceof Prisma.PrismaClientKnownRequestError && err.code === 'P2002') {
        return { row: await this.prisma.approvalRequest.findUniqueOrThrow({ where: { id: p.id } }), fresh: false };
      }
      throw err;
    }
    await this.audit.append({ action: 'APPROVAL_REQUESTED', actorId: p.analystId, datasetId: p.datasetId, payload: { approvalId: row.id, epsilonCostMicro: p.epsilonCostMicro } });
    this.ws.emit('approval.requested', [`dpo:${p.datasetId}`], { id: row.id, datasetId: p.datasetId, analystId: p.analystId, epsilonCostMicro: p.epsilonCostMicro });
    return { row, fresh: true };
  }

  decide(user: AuthUser, id: string, decision: 'APPROVED' | 'REJECTED', comment?: string) {
    return this.doDecide(user, id, decision, comment);
  }

  private async doDecide(user: AuthUser, id: string, decision: 'APPROVED' | 'REJECTED', comment?: string) {
    const req = await this.prisma.approvalRequest.findUnique({ where: { id }, include: { dataset: true } });
    if (!req) throw new NotFoundException();
    if (req.analystId === user.id) throw new ForbiddenException('cannot decide your own request');
    if (decision === 'REJECTED' && !comment?.trim()) throw new BadRequestException('a comment is required when rejecting');
    if (req.expiresAt && req.expiresAt < new Date() && req.status === 'PENDING') {
      await this.prisma.approvalRequest.updateMany({ where: { id, status: 'PENDING' }, data: { status: 'EXPIRED' } });
      throw new ConflictException('request expired');
    }
    // decided once: only a PENDING request can change
    const r = await this.prisma.approvalRequest.updateMany({
      where: { id, status: 'PENDING' },
      data: { status: decision, decidedBy: user.id, decidedAt: new Date(), comment: comment ?? null },
    });
    if (r.count !== 1) throw new ConflictException('request already decided or expired');
    if (decision === 'APPROVED') {
      // the grant is valid for APPROVAL_TTL_HOURS from the decision
      const expiresAt = new Date(Date.now() + this.cfg.approvalTtlHours * 3_600_000);
      try {
        await this.engine.grantApproval({
          id,
          datasetEngineId: req.dataset.engineId,
          userId: req.analystId,
          sqlHash: Buffer.from(req.sqlHash).toString('utf8'),
          expiresAt,
        });
      } catch (err) {
        // the engine never heard about it, so reopen the request and let the DPO try again
        await this.prisma.approvalRequest.updateMany({ where: { id, status: 'APPROVED' }, data: { status: 'PENDING', decidedBy: null, decidedAt: null, comment: null } });
        throw err;
      }
      await this.prisma.approvalRequest.update({ where: { id }, data: { expiresAt } });
    }
    this.metrics.approvals.inc({ decision });
    await this.audit.append({ action: 'APPROVAL_DECIDED', actorId: user.id, datasetId: req.datasetId, payload: { approvalId: id, decision, comment: comment ?? null, analystId: req.analystId } });
    this.ws.emit('approval.decided', [`user:${req.analystId}`, `dpo:${req.datasetId}`], { id, datasetId: req.datasetId, analystId: req.analystId, decision, comment: comment ?? null });
    return this.prisma.approvalRequest.findUniqueOrThrow({ where: { id } });
  }

  /** APPROVED -> USED, exactly once. Returns false if it was not in APPROVED state. */
  async markUsed(id: string): Promise<boolean> {
    const r = await this.prisma.approvalRequest.updateMany({ where: { id, status: 'APPROVED' }, data: { status: 'USED' } });
    return r.count === 1;
  }
}
