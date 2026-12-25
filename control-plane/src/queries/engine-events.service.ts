import { Inject, Injectable, Logger, OnApplicationBootstrap, OnApplicationShutdown } from '@nestjs/common';
import { ENGINE_CLIENT, type EngineClient, EngineEvent, ImportState } from '../engine/engine-client';
import { PrismaService } from '../prisma/prisma.service';
import { NotificationsGateway } from '../notifications/notifications.gateway';
import { ApprovalsService } from '../approvals/approvals.service';
import { QueriesService } from './queries.service';

export const BACKOFF_MIN_MS = 500;
export const BACKOFF_MAX_MS = 30_000;

/**
 * Reads the engine's event stream: psql queries, approvals, import progress. An event can come
 * twice, so every handler is idempotent (query_log by query id, approval_request by approval id).
 * The last seq is saved in engine_cursor, and after a restart or a dropped stream we go on from
 * there. Reconnects back off exponentially.
 */
@Injectable()
export class EngineEventsService implements OnApplicationBootstrap, OnApplicationShutdown {
  private readonly log = new Logger(EngineEventsService.name);
  private readonly abort = new AbortController();
  private running?: Promise<void>;
  /** Overridable in tests. */
  sleep: (ms: number) => Promise<void> = (ms) => new Promise((r) => setTimeout(r, ms));

  constructor(
    @Inject(ENGINE_CLIENT) private readonly engine: EngineClient,
    private readonly prisma: PrismaService,
    private readonly queries: QueriesService,
    private readonly approvals: ApprovalsService,
    private readonly ws: NotificationsGateway,
  ) {}

  onApplicationBootstrap() {
    this.running = this.consume();
  }
  async onApplicationShutdown() {
    this.abort.abort();
    await this.running?.catch(() => undefined);
  }

  async loadCursor(): Promise<bigint> {
    return (await this.prisma.engineCursor.findUnique({ where: { id: 1 } }))?.seq ?? 0n;
  }

  async saveCursor(seq: bigint) {
    await this.prisma.engineCursor.upsert({ where: { id: 1 }, create: { id: 1, seq }, update: { seq, updatedAt: new Date() } });
  }

  /** Runs until `stop` (or shutdown) aborts it. */
  async consume(stop: AbortSignal = this.abort.signal) {
    let backoff = BACKOFF_MIN_MS;
    while (!stop.aborted && !this.abort.signal.aborted) {
      try {
        let cursor = await this.loadCursor();
        let first = true;
        for await (const e of this.engine.streamEvents(cursor, stop)) {
          backoff = BACKOFF_MIN_MS;
          if (first && e.seq < cursor) {
            // The engine sends only seq > cursor. If its log is younger than our cursor (data directory
            // replaced), it starts over from the beginning, and we follow.
            this.log.warn(`engine event log restarted (got seq ${e.seq}, cursor ${cursor}); resetting cursor`);
            cursor = e.seq - 1n;
          }
          first = false;
          if (e.seq <= cursor) continue; // duplicate delivery
          await this.handleWithRetry(e);
          cursor = e.seq;
          await this.saveCursor(cursor);
        }
        if (stop.aborted) break;
        this.log.warn('event stream ended; reconnecting');
      } catch (err) {
        if (stop.aborted) break;
        this.log.warn(`event stream error: ${err}; retrying in ${backoff} ms`);
      }
      await this.sleep(backoff);
      backoff = Math.min(backoff * 2, BACKOFF_MAX_MS);
    }
  }

  private async handleWithRetry(e: EngineEvent) {
    for (let attempt = 1; ; attempt++) {
      try {
        return await this.handle(e);
      } catch (err) {
        if (attempt >= 3) {
          this.log.error(`event ${e.seq} (${e.type}) dropped after ${attempt} attempts: ${err}`);
          return;
        }
        await this.sleep(100 * attempt);
      }
    }
  }

  async handle(e: EngineEvent) {
    const ds = await this.prisma.dataset.findUnique({ where: { engineId: e.datasetEngineId }, select: { id: true } });
    if (!ds) return;
    switch (e.type) {
      case 'QUERY_EXECUTED':
      case 'QUERY_REJECTED':
      case 'QUERY_FAILED': {
        if (!e.queryId || !e.userId) return;
        const status = e.type === 'QUERY_EXECUTED' ? 'OK' : e.type === 'QUERY_REJECTED' ? 'REJECTED' : 'ERROR';
        if (!(await this.prisma.user.findUnique({ where: { id: e.userId }, select: { id: true } }))) return;
        const fresh = await this.queries.record({
          queryId: e.queryId, datasetId: ds.id, userId: e.userId, sql: e.sql ?? '', sqlHash: e.sqlHash,
          status, epsilonCostMicro: e.epsilonMicro ?? 0n, errorCode: e.sqlstate, durationMs: e.durationMs,
        });
        if (fresh) this.ws.emit('query.executed', [`user:${e.userId}`], { queryId: e.queryId, datasetId: ds.id, status });
        return;
      }
      case 'APPROVAL_REQUESTED': {
        if (!e.approvalId || !e.userId || !e.sqlHash) return;
        if (!(await this.prisma.user.findUnique({ where: { id: e.userId }, select: { id: true } }))) return;
        await this.approvals.createFromEngine({
          id: e.approvalId, datasetId: ds.id, analystId: e.userId, sqlText: e.sql ?? '', sqlHash: e.sqlHash,
          epsilonCostMicro: e.epsilonMicro ?? 0n, deltaCostPico: e.deltaPico ?? 0n,
        });
        return;
      }
      case 'APPROVAL_USED':
        if (e.approvalId) await this.approvals.markUsed(e.approvalId);
        return;
      case 'IMPORT_PROGRESS': {
        if (!e.importJobId) return;
        const job = await this.engine.getImportStatus(e.importJobId);
        if (!job.table) return;
        const state: ImportState = job.state;
        await this.prisma.datasetTable.updateMany({
          where: { datasetId: ds.id, name: job.table },
          data: { importStatus: state, ...(state === 'DONE' ? { rowCount: job.rowsImported } : {}) },
        });
        this.ws.emit('import.progress', [`owner:${ds.id}`], { datasetId: ds.id, table: job.table, state, rows: job.rowsImported });
        return;
      }
    }
  }
}
