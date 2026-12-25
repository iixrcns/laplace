import { BadRequestException, ForbiddenException, HttpException, HttpStatus, Inject, Injectable } from '@nestjs/common';
import { Prisma } from '../generated/prisma/client';
import { PrismaService } from '../prisma/prisma.service';
import { ENGINE_CLIENT, type EngineClient, QueryStatusName } from '../engine/engine-client';
import { AuditService } from '../audit/audit.service';
import { ApprovalsService } from '../approvals/approvals.service';
import { NotificationsGateway } from '../notifications/notifications.gateway';
import { MetricsService } from '../metrics/metrics.service';
import { type AuthUser } from '../common/decorators';
import { sha256, uuidv7 } from '../common/hash';

export interface RunParams {
  user: AuthUser;
  datasetId: string;
  sql: string;
  epsilonMicro?: number;
  approvalId?: string;
}

@Injectable()
export class QueriesService {
  constructor(
    private readonly prisma: PrismaService,
    @Inject(ENGINE_CLIENT) private readonly engine: EngineClient,
    private readonly audit: AuditService,
    private readonly approvals: ApprovalsService,
    private readonly ws: NotificationsGateway,
    private readonly metrics: MetricsService,
  ) {}

  /** The approval must exist, belong to the caller/dataset and be APPROVED; the engine verifies the SQL hash itself (LDB05). */
  private async checkApproval(p: RunParams) {
    if (!p.approvalId) return;
    const a = await this.prisma.approvalRequest.findUnique({ where: { id: p.approvalId } });
    const ok = a && a.analystId === p.user.id && a.datasetId === p.datasetId && a.status === 'APPROVED' && (!a.expiresAt || a.expiresAt > new Date());
    if (!ok) throw new HttpException({ code: 'LDB05', message: 'approval not found, not approved, expired or already used' }, HttpStatus.UNPROCESSABLE_ENTITY);
  }

  private settings(epsilonMicro?: number, approvalId?: string) {
    return { epsilonMicro: epsilonMicro !== undefined ? BigInt(epsilonMicro) : undefined, approvalId };
  }

  async run(p: RunParams) {
    if (!p.sql.trim()) throw new BadRequestException('empty sql');
    const ds = await this.prisma.dataset.findUniqueOrThrow({ where: { id: p.datasetId } });
    await this.checkApproval(p);
    const queryId = uuidv7();
    const req = { queryId, userId: p.user.id, datasetEngineId: ds.engineId, sql: p.sql, settings: this.settings(p.epsilonMicro, p.approvalId) };
    const resp = await this.engine.executeQuery(req);
    this.metrics.queries.inc({ status: resp.status });
    const logged = await this.record({
      queryId, datasetId: p.datasetId, userId: p.user.id, sql: p.sql, sqlHash: resp.error?.sqlHash,
      status: resp.status, epsilonCostMicro: resp.epsilonSpentMicro, errorCode: resp.error?.sqlstate, durationMs: resp.durationMs,
    });

    if (resp.status === 'OK') {
      if (p.approvalId) await this.approvals.markUsed(p.approvalId);
      if (logged) this.ws.emit('query.executed', [`user:${p.user.id}`], { queryId, datasetId: p.datasetId, status: 'OK', epsilonCostMicro: resp.epsilonSpentMicro });
      return {
        queryId, status: 'OK',
        columns: resp.columns.map((c) => c.name), columnTypes: resp.columns.map((c) => c.type), rows: resp.rows,
        mechanisms: resp.mechanisms, epsilonCostMicro: resp.epsilonSpentMicro, deltaCostPico: resp.deltaSpentPico,
        epsilonRemainingMicro: resp.epsilonRemainingMicro, notices: resp.notices, durationMs: resp.durationMs,
      };
    }
    const err = resp.error!;
    if (err.sqlstate === 'LDB03') {
      if (!err.approvalId || !err.sqlHash) throw new HttpException({ code: 'XX000', message: 'engine returned LDB03 without approval_id/sql_hash' }, HttpStatus.BAD_GATEWAY);
      // cost of the approved run: ask the engine (it also knows delta); fall back to the requested epsilon
      const cost = await this.engine.explainPrivacy(req).catch(() => undefined);
      const { row } = await this.approvals.createFromEngine({
        id: err.approvalId, datasetId: p.datasetId, analystId: p.user.id, sqlText: p.sql, sqlHash: err.sqlHash,
        epsilonCostMicro: cost?.epsilonCostMicro ?? req.settings.epsilonMicro ?? 0n, deltaCostPico: cost?.deltaCostPico ?? 0n,
      });
      throw new HttpException({ code: 'LDB03', message: err.message || 'approval required', hint: row.id, approvalId: row.id, queryId }, HttpStatus.ACCEPTED);
    }
    const status = resp.status === 'ERROR' ? HttpStatus.BAD_REQUEST : HttpStatus.UNPROCESSABLE_ENTITY;
    throw new HttpException({ code: err.sqlstate, message: err.message, hint: err.hint, queryId }, status);
  }

  async explain(p: Pick<RunParams, 'user' | 'datasetId' | 'sql' | 'epsilonMicro'>) {
    if (!p.sql.trim()) throw new BadRequestException('empty sql');
    const ds = await this.prisma.dataset.findUniqueOrThrow({ where: { id: p.datasetId } });
    const r = await this.engine.explainPrivacy({ queryId: uuidv7(), userId: p.user.id, datasetEngineId: ds.engineId, sql: p.sql, settings: this.settings(p.epsilonMicro) });
    if (r.error) {
      throw new HttpException({ code: r.error.sqlstate, message: r.error.message, hint: r.error.hint }, /^LDB\d+$/.test(r.error.sqlstate) ? HttpStatus.UNPROCESSABLE_ENTITY : HttpStatus.BAD_REQUEST);
    }
    return r;
  }

  /**
   * Writes query_log + audit_event, returns true if the row is new. Idempotent by query id, because
   * the engine stream can repeat an event or bring one we already logged from the console.
   * `sqlHash` is the engine's hash if we have it. If not, we store a plain SHA-256 of the text, which
   * is no good as an approval hash.
   */
  async record(e: { queryId: string; datasetId: string; userId: string; sql: string; sqlHash?: string; status: QueryStatusName; epsilonCostMicro: bigint; errorCode?: string; durationMs?: number }): Promise<boolean> {
    const cost = e.status === 'OK' ? e.epsilonCostMicro : 0n;
    try {
      await this.prisma.queryLog.create({
        data: {
          id: e.queryId, datasetId: e.datasetId, userId: e.userId, sqlText: e.sql,
          sqlHash: e.sqlHash ? new Uint8Array(Buffer.from(e.sqlHash, 'utf8')) : sha256(e.sql),
          epsilonCostMicro: cost, status: e.status, errorCode: e.errorCode ?? null, durationMs: e.durationMs ?? null,
        },
      });
    } catch (err) {
      if (err instanceof Prisma.PrismaClientKnownRequestError && err.code === 'P2002') return false;
      throw err;
    }
    await this.audit.append({
      action: e.status === 'OK' ? 'QUERY_EXECUTED' : e.status === 'ERROR' ? 'QUERY_FAILED' : 'QUERY_REJECTED',
      actorId: e.userId, datasetId: e.datasetId,
      payload: { queryId: e.queryId, sqlHash: e.sqlHash ?? null, epsilonCostMicro: cost, errorCode: e.errorCode ?? null },
    });
    return true;
  }

  /** mine=true or no dataset: own queries. Dataset + OWNER/DPO role: all queries of that dataset. */
  async history(user: AuthUser, q: { dataset?: string; mine?: boolean; limit?: number }) {
    const where: Prisma.QueryLogWhereInput = {};
    if (q.dataset) {
      where.datasetId = q.dataset;
      const ds = await this.prisma.dataset.findUnique({ where: { id: q.dataset }, select: { orgId: true } });
      const staff = ds ? await this.prisma.membership.count({ where: { userId: user.id, orgId: ds.orgId, role: { in: ['OWNER', 'DPO'] } } }) : 0;
      if (!q.mine && !staff) {
        if (!ds) throw new ForbiddenException();
        where.userId = user.id;
      }
    } else {
      where.userId = user.id;
    }
    if (q.mine) where.userId = user.id;
    return this.prisma.queryLog.findMany({ where, orderBy: { createdAt: 'desc' }, take: Math.min(q.limit ?? 100, 500) });
  }
}
