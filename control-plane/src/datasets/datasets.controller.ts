import { BadRequestException, Body, ConflictException, Controller, Delete, Get, NotFoundException, Param, ParseUUIDPipe, Post, Put, Query } from '@nestjs/common';
import { OrgRole } from '../generated/prisma/client';
import { type AuthUser, CurrentUser, DatasetScope, Roles } from '../common/decorators';
import { PrismaService } from '../prisma/prisma.service';
import { Inject } from '@nestjs/common';
import { ENGINE_CLIENT, type EngineClient } from '../engine/engine-client';
import { EngineSyncService } from '../engine/engine-sync.service';
import { AuditService } from '../audit/audit.service';
import { CreateDatasetDto, GrantDto, PolicyDto } from './dto';

@Controller('datasets')
export class DatasetsController {
  constructor(
    private readonly prisma: PrismaService,
    @Inject(ENGINE_CLIENT) private readonly engine: EngineClient,
    private readonly sync: EngineSyncService,
    private readonly audit: AuditService,
  ) {}

  /** OWNER/DPO see all datasets of their orgs; analysts only those they were granted. */
  @Get()
  async list(@CurrentUser() u: AuthUser) {
    const ms = await this.prisma.membership.findMany({ where: { userId: u.id } });
    const staffOrgs = ms.filter((m) => m.role !== 'ANALYST').map((m) => m.orgId);
    const analystOrgs = ms.filter((m) => m.role === 'ANALYST').map((m) => m.orgId);
    return this.prisma.dataset.findMany({
      where: {
        OR: [
          { orgId: { in: staffOrgs } },
          { orgId: { in: analystOrgs }, grants: { some: { userId: u.id } } },
        ],
      },
      orderBy: { createdAt: 'desc' },
    });
  }

  @Post()
  @Roles(OrgRole.OWNER)
  @DatasetScope({ from: 'org', body: true })
  async create(@CurrentUser() u: AuthUser, @Body() dto: CreateDatasetDto) {
    const clash = await this.prisma.dataset.findFirst({ where: { name: dto.name } });
    if (clash) throw new ConflictException('dataset name already in use (it is the PostgreSQL database name)');
    const { engineId } = await this.engine.createDataset({
      name: dto.name,
      privacyUnit: dto.privacyUnit,
      epsilonTotalMicro: BigInt(dto.epsilonTotalMicro),
      deltaTotalPico: BigInt(dto.deltaTotalPico),
      shardCount: dto.shardCount,
      floatGranularity: dto.floatGranularity,
    });
    // sensible defaults, the DPO tightens them afterwards
    const maxEps = Math.min(dto.epsilonTotalMicro, 1_000_000);
    const ds = await this.prisma.dataset.create({
      data: {
        orgId: dto.orgId,
        engineId,
        name: dto.name,
        privacyUnit: dto.privacyUnit,
        epsilonTotalMicro: BigInt(dto.epsilonTotalMicro),
        deltaTotalPico: BigInt(dto.deltaTotalPico),
        shardCount: dto.shardCount,
        ...(dto.floatGranularity !== undefined ? { floatGranularity: dto.floatGranularity } : {}),
        status: 'READY',
        policy: {
          create: {
            maxEpsilonPerQuery: BigInt(maxEps),
            autoApproveEpsilon: BigInt(Math.floor(maxEps / 2)),
            defaultEpsilonMicro: BigInt(Math.min(maxEps, 100_000)),
          },
        },
      },
    });
    await this.audit.append({ action: 'DATASET_CREATED', actorId: u.id, datasetId: ds.id, payload: { name: ds.name, epsilonTotalMicro: ds.epsilonTotalMicro, deltaTotalPico: ds.deltaTotalPico } });
    await this.sync.pushPolicy(ds.id);
    return ds;
  }

  @Get(':id')
  @Roles(OrgRole.OWNER, OrgRole.DPO, OrgRole.ANALYST)
  async get(@Param('id', ParseUUIDPipe) id: string) {
    const ds = await this.prisma.dataset.findUnique({ where: { id }, include: { policy: true } });
    if (!ds) throw new NotFoundException();
    return ds;
  }

  @Get(':id/budget')
  @Roles(OrgRole.OWNER, OrgRole.DPO, OrgRole.ANALYST)
  async budget(@Param('id', ParseUUIDPipe) id: string) {
    const ds = await this.prisma.dataset.findUniqueOrThrow({ where: { id } });
    const b = await this.engine.getBudget(ds.engineId);
    return { ...b, epsilonRemainingMicro: b.epsilonTotalMicro - b.epsilonSpentMicro - b.epsilonReservedMicro, deltaRemainingPico: b.deltaTotalPico - b.deltaSpentPico };
  }

  /**
   * Cumulative epsilon spent over time from query_log (OK queries only).
   * bucket=hour (default): one point per hour with activity (value = cumulative total at the end of that hour);
   * bucket=query: one point per query (last 5000).
   */
  @Get(':id/budget/history')
  @Roles(OrgRole.OWNER, OrgRole.DPO)
  async budgetHistory(@Param('id', ParseUUIDPipe) id: string, @Query('bucket') bucket = 'hour') {
    if (bucket !== 'hour' && bucket !== 'query') throw new BadRequestException('bucket must be hour or query');
    const rows =
      bucket === 'hour'
        ? await this.prisma.$queryRaw<{ ts: Date; eps: string; n: bigint }[]>`
            SELECT date_trunc('hour', created_at) AS ts, sum(epsilon_cost_micro)::text AS eps, count(*) AS n
            FROM query_log WHERE dataset_id = ${id}::uuid AND status = 'OK'
            GROUP BY 1 ORDER BY 1`
        : await this.prisma.$queryRaw<{ ts: Date; eps: string; n: bigint }[]>`
            SELECT created_at AS ts, epsilon_cost_micro::text AS eps, 1::bigint AS n FROM (
              SELECT created_at, epsilon_cost_micro FROM query_log WHERE dataset_id = ${id}::uuid AND status = 'OK'
              ORDER BY created_at DESC LIMIT 5000) t ORDER BY created_at`;
    let total = 0n;
    const points = rows.map((r) => {
      total += BigInt(r.eps);
      return { ts: r.ts, queries: Number(r.n), epsilonMicro: BigInt(r.eps), epsilonSpentMicro: total };
    });
    return { bucket, points };
  }

  // policy
  @Get(':id/policy')
  @Roles(OrgRole.OWNER, OrgRole.DPO, OrgRole.ANALYST)
  async policy(@Param('id', ParseUUIDPipe) id: string) {
    const p = await this.prisma.policy.findUnique({ where: { datasetId: id } });
    if (!p) throw new NotFoundException();
    return p;
  }

  @Put(':id/policy')
  @Roles(OrgRole.OWNER, OrgRole.DPO)
  async putPolicy(@CurrentUser() u: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Body() dto: PolicyDto) {
    if (dto.defaultEpsilonMicro > dto.maxEpsilonPerQuery) throw new BadRequestException('defaultEpsilonMicro must be <= maxEpsilonPerQuery');
    const ds = await this.prisma.dataset.findUniqueOrThrow({ where: { id } });
    if (BigInt(dto.maxEpsilonPerQuery) > ds.epsilonTotalMicro) throw new BadRequestException('maxEpsilonPerQuery exceeds the dataset total budget');
    const data = {
      maxEpsilonPerQuery: BigInt(dto.maxEpsilonPerQuery),
      autoApproveEpsilon: BigInt(dto.autoApproveEpsilon),
      defaultMaxGroups: dto.defaultMaxGroups,
      defaultMaxRows: dto.defaultMaxRows,
      defaultEpsilonMicro: BigInt(dto.defaultEpsilonMicro),
      ...(dto.defaultDeltaPico !== undefined ? { defaultDeltaPico: BigInt(dto.defaultDeltaPico) } : {}),
    };
    const before = await this.prisma.policy.findUnique({ where: { datasetId: id } });
    const after = await this.prisma.policy.upsert({
      where: { datasetId: id },
      create: { datasetId: id, ...data },
      update: { ...data, version: { increment: 1 } },
    });
    await this.audit.append({ action: 'POLICY_CHANGED', actorId: u.id, datasetId: id, payload: { before, after } });
    await this.sync.pushPolicy(id);
    return after;
  }

  // grants
  @Get(':id/grants')
  @Roles(OrgRole.OWNER, OrgRole.DPO)
  grants(@Param('id', ParseUUIDPipe) id: string) {
    return this.prisma.datasetGrant.findMany({ where: { datasetId: id }, select: { userId: true, grantedBy: true, user: { select: { email: true } } } });
  }

  @Post(':id/grants')
  @Roles(OrgRole.OWNER, OrgRole.DPO)
  async grant(@CurrentUser() u: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Body() dto: GrantDto) {
    const ds = await this.prisma.dataset.findUniqueOrThrow({ where: { id } });
    const isAnalyst = await this.prisma.membership.findUnique({ where: { userId_orgId_role: { userId: dto.userId, orgId: ds.orgId, role: 'ANALYST' } } });
    if (!isAnalyst) throw new BadRequestException('user is not an ANALYST in the dataset organization');
    const g = await this.prisma.datasetGrant.upsert({
      where: { datasetId_userId: { datasetId: id, userId: dto.userId } },
      create: { datasetId: id, userId: dto.userId, grantedBy: u.id },
      update: {},
    });
    await this.audit.append({ action: 'GRANT_ADDED', actorId: u.id, datasetId: id, payload: { userId: dto.userId } });
    await this.sync.pushAuth();
    return g;
  }

  @Delete(':id/grants')
  @Roles(OrgRole.OWNER, OrgRole.DPO)
  async revokeGrant(@CurrentUser() u: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Query('userId', ParseUUIDPipe) userId: string) {
    const r = await this.prisma.datasetGrant.deleteMany({ where: { datasetId: id, userId } });
    await this.audit.append({ action: 'GRANT_REMOVED', actorId: u.id, datasetId: id, payload: { userId } });
    await this.sync.pushAuth();
    return { removed: r.count };
  }
}
