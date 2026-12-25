import { BadRequestException, Body, ConflictException, Controller, Delete, Get, HttpCode, Inject, NotFoundException, Param, ParseUUIDPipe, Post, Put } from '@nestjs/common';
import { OrgRole, Prisma } from '../generated/prisma/client';
import { type AuthUser, CallerRoles, CurrentUser, DatasetScope, Roles } from '../common/decorators';
import { PrismaService } from '../prisma/prisma.service';
import { ColumnSpec, ENGINE_CLIENT, type EngineClient } from '../engine/engine-client';
import { AuditService } from '../audit/audit.service';
import { NotificationsGateway } from '../notifications/notifications.gateway';
import { CreateTableDto, ImportDto, SchemaDto } from './dto';

const ALL = [OrgRole.OWNER, OrgRole.DPO, OrgRole.ANALYST];

function toSpec(c: { name: string; type: any; isPrivacyUnit: boolean; lowerBound: Prisma.Decimal | null; upperBound: Prisma.Decimal | null; publicDomain: unknown }): ColumnSpec {
  return { name: c.name, type: c.type, isPrivacyUnit: c.isPrivacyUnit, lowerBound: c.lowerBound?.toString() ?? null, upperBound: c.upperBound?.toString() ?? null, publicDomain: (c.publicDomain as ColumnSpec['publicDomain']) ?? null };
}

function validateColumns(cols: { name: string; type: string; isPrivacyUnit?: boolean; lowerBound?: string; upperBound?: string; publicDomain?: unknown }[]) {
  const names = new Set<string>();
  for (const c of cols) {
    if (names.has(c.name)) throw new BadRequestException(`duplicate column ${c.name}`);
    names.add(c.name);
    const lo = c.lowerBound, hi = c.upperBound;
    for (const v of [lo, hi]) if (v !== undefined && Number.isNaN(Number(v))) throw new BadRequestException(`bound of ${c.name} is not numeric`);
    if (lo !== undefined && hi !== undefined && Number(lo) > Number(hi)) throw new BadRequestException(`lower bound > upper bound for ${c.name}`);
  }
}

@Controller()
export class TablesController {
  constructor(
    private readonly prisma: PrismaService,
    @Inject(ENGINE_CLIENT) private readonly engine: EngineClient,
    private readonly audit: AuditService,
    private readonly ws: NotificationsGateway,
  ) {}

  /** rowCount is only visible to OWNER. */
  @Get('datasets/:id/tables')
  @Roles(...ALL)
  async list(@Param('id', ParseUUIDPipe) id: string, @CallerRoles() roles: Set<OrgRole>) {
    const tables = await this.prisma.datasetTable.findMany({ where: { datasetId: id }, include: { columns: true }, orderBy: { name: 'asc' } });
    return tables.map((t) => (roles.has('OWNER') ? t : { ...t, rowCount: undefined }));
  }

  /** Creates the table and infers its schema through the engine from the uploaded source. */
  @Post('datasets/:id/tables')
  @Roles(OrgRole.OWNER)
  async create(@CurrentUser() u: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Body() dto: CreateTableDto) {
    if (await this.prisma.datasetTable.findUnique({ where: { datasetId_name: { datasetId: id, name: dto.name } } })) throw new ConflictException('table exists');
    const { columns } = await this.engine.inferSchema({ sourceUri: dto.sourceUri });
    const t = await this.prisma.datasetTable.create({
      data: {
        datasetId: id,
        name: dto.name,
        sourceUri: dto.sourceUri,
        columns: { create: columns.map((c) => ({ name: c.name, type: c.type, isPrivacyUnit: c.isPrivacyUnit ?? false, lowerBound: c.lowerBound ?? null, upperBound: c.upperBound ?? null, ...(c.publicDomain !== undefined && c.publicDomain !== null ? { publicDomain: c.publicDomain as Prisma.InputJsonValue } : {}) })) },
      },
      include: { columns: true },
    });
    await this.audit.append({ action: 'TABLE_CREATED', actorId: u.id, datasetId: id, payload: { table: dto.name, columns: columns.length } });
    return t;
  }

  @Get('tables/:id')
  @DatasetScope({ from: 'table' })
  @Roles(...ALL)
  async get(@Param('id', ParseUUIDPipe) id: string, @CallerRoles() roles: Set<OrgRole>) {
    const t = await this.prisma.datasetTable.findUnique({ where: { id }, include: { columns: true } });
    if (!t) throw new NotFoundException();
    return roles.has('OWNER') ? t : { ...t, rowCount: undefined };
  }

  /** Replaces the column metadata (types, privacy unit, bounds, public domains). */
  @Put('tables/:id/schema')
  @DatasetScope({ from: 'table' })
  @Roles(OrgRole.OWNER)
  async putSchema(@CurrentUser() u: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Body() dto: SchemaDto) {
    validateColumns(dto.columns);
    const t = await this.prisma.datasetTable.findUniqueOrThrow({ where: { id }, include: { dataset: true } });
    if (t.importStatus === 'RUNNING') throw new ConflictException('import in progress');
    const pu = dto.columns.filter((c) => c.isPrivacyUnit);
    if (pu.length > 1) throw new BadRequestException('at most one privacy unit column');
    if (pu.length === 1 && pu[0].name !== t.dataset.privacyUnit) throw new BadRequestException(`privacy unit column must be ${t.dataset.privacyUnit}`);
    await this.prisma.$transaction([
      this.prisma.columnMeta.deleteMany({ where: { tableId: id } }),
      this.prisma.columnMeta.createMany({
        data: dto.columns.map((c) => ({
          tableId: id, name: c.name, type: c.type, isPrivacyUnit: c.isPrivacyUnit ?? false,
          lowerBound: c.lowerBound ?? null, upperBound: c.upperBound ?? null,
          publicDomain: c.publicDomain === undefined || c.publicDomain === null ? Prisma.DbNull : (c.publicDomain as Prisma.InputJsonValue),
        })),
      }),
    ]);
    await this.audit.append({ action: 'SCHEMA_CHANGED', actorId: u.id, datasetId: t.datasetId, payload: { table: t.name, columns: dto.columns.map((c) => c.name) } });
    return this.prisma.datasetTable.findUnique({ where: { id }, include: { columns: true } });
  }

  @Delete('tables/:id')
  @DatasetScope({ from: 'table' })
  @Roles(OrgRole.OWNER)
  @HttpCode(204)
  async remove(@CurrentUser() u: AuthUser, @Param('id', ParseUUIDPipe) id: string) {
    const t = await this.prisma.datasetTable.findUniqueOrThrow({ where: { id } });
    await this.prisma.datasetTable.delete({ where: { id } });
    await this.audit.append({ action: 'TABLE_DELETED', actorId: u.id, datasetId: t.datasetId, payload: { table: t.name } });
  }

  @Post('tables/:id/import')
  @DatasetScope({ from: 'table' })
  @Roles(OrgRole.OWNER)
  async startImport(@CurrentUser() u: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Body() dto: ImportDto) {
    const t = await this.prisma.datasetTable.findUniqueOrThrow({ where: { id }, include: { columns: true, dataset: true } });
    if (t.importStatus === 'RUNNING') throw new ConflictException('import already running');
    if (t.columns.length === 0) throw new BadRequestException('define the schema first');
    if (!t.columns.some((c) => c.isPrivacyUnit)) throw new BadRequestException('mark the privacy unit column first');
    const sourceUri = dto.sourceUri ?? t.sourceUri;
    if (!sourceUri) throw new BadRequestException('sourceUri is required: the table has no stored source');
    const job = await this.engine.startImport({ datasetEngineId: t.dataset.engineId, table: t.name, sourceUri, columns: t.columns.map(toSpec) });
    await this.prisma.datasetTable.update({ where: { id }, data: { sourceUri, importStatus: job.state, rowCount: job.state === 'DONE' ? job.rowsImported : null } });
    await this.audit.append({ action: 'IMPORT_STARTED', actorId: u.id, datasetId: t.datasetId, payload: { table: t.name, jobId: job.jobId } });
    this.ws.emit('import.progress', [`owner:${t.datasetId}`], { datasetId: t.datasetId, table: t.name, state: job.state });
    return { jobId: job.jobId, state: job.state };
  }

  @Get('tables/:id/import-status/:jobId')
  @DatasetScope({ from: 'table' })
  @Roles(OrgRole.OWNER)
  status(@Param('jobId') jobId: string) {
    return this.engine.getImportStatus(jobId);
  }
}

