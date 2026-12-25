import { Inject, Injectable, Logger, OnModuleInit } from '@nestjs/common';
import { PrismaService } from '../prisma/prisma.service';
import { AuthSnapshot, ENGINE_CLIENT, type EngineClient, PolicySnapshot } from './engine-client';

/**
 * Pushes state from PostgreSQL to the engine. Tokens, grants or memberships changed: send the
 * full PushAuth snapshot. A policy changed: PushPolicy. On start-up and after a reconnect we
 * send everything. Pushes go one at a time, so an old snapshot can't overtake a newer one.
 */
@Injectable()
export class EngineSyncService implements OnModuleInit {
  private readonly log = new Logger(EngineSyncService.name);
  private generation = 0;
  private chain: Promise<unknown> = Promise.resolve();

  constructor(
    private readonly prisma: PrismaService,
    @Inject(ENGINE_CLIENT) private readonly engine: EngineClient,
  ) {}

  async onModuleInit() {
    this.engine.onReconnect(() => void this.pushAll().catch((e) => this.log.error(`resync failed: ${e}`)));
    await this.pushAll().catch((e) => this.log.error(`initial sync failed: ${e}`));
  }

  async pushAll() {
    await this.pushAuth();
    const policies = await this.prisma.policy.findMany({ select: { datasetId: true } });
    for (const p of policies) await this.pushPolicy(p.datasetId);
  }

  async buildAuthSnapshot(generation: number): Promise<AuthSnapshot> {
    const now = new Date();
    const tokens = await this.prisma.apiToken.findMany({
      where: { revokedAt: null, expiresAt: { gt: now }, user: { blockedAt: null } },
      select: { hash: true, userId: true, expiresAt: true, user: { select: { email: true } } },
    });
    const grants = await this.prisma.datasetGrant.findMany({
      where: { user: { blockedAt: null } },
      select: { userId: true, dataset: { select: { engineId: true, orgId: true } } },
    });
    // membership check per (user, org): done in memory to keep the query simple
    const memberships = await this.prisma.membership.findMany({
      where: { role: 'ANALYST', userId: { in: [...new Set(grants.map((g) => g.userId))] } },
      select: { userId: true, orgId: true },
    });
    const ok = new Set(memberships.map((m) => `${m.userId}:${m.orgId}`));
    return {
      generation,
      tokens: tokens.map((t) => ({ tokenHash: Buffer.from(t.hash).toString('hex'), userId: t.userId, userName: t.user.email, expiresAt: t.expiresAt })),
      grants: grants
        .filter((g) => ok.has(`${g.userId}:${g.dataset.orgId}`))
        .map((g) => ({ datasetEngineId: g.dataset.engineId, userId: g.userId })),
    };
  }

  /** Call after any change to tokens, grants, memberships or user blocking. */
  pushAuth(): Promise<void> {
    return this.enqueue(async () => {
      const snap = await this.buildAuthSnapshot(++this.generation);
      await this.engine.pushAuth(snap);
    });
  }

  pushPolicy(datasetId: string): Promise<void> {
    return this.enqueue(async () => {
      const p = await this.prisma.policy.findUnique({ where: { datasetId }, include: { dataset: { select: { engineId: true } } } });
      if (!p) return;
      const snap: PolicySnapshot = {
        datasetEngineId: p.dataset.engineId,
        maxEpsilonPerQueryMicro: p.maxEpsilonPerQuery,
        autoApproveEpsilonMicro: p.autoApproveEpsilon,
        defaultMaxGroups: p.defaultMaxGroups,
        defaultMaxRows: p.defaultMaxRows,
        defaultEpsilonMicro: p.defaultEpsilonMicro,
        defaultDeltaPico: p.defaultDeltaPico,
        version: p.version,
      };
      await this.engine.pushPolicy(snap);
    });
  }

  private enqueue(fn: () => Promise<void>): Promise<void> {
    const run = this.chain.then(fn, fn);
    this.chain = run.catch(() => undefined);
    return run;
  }
}
