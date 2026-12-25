import { Controller, ForbiddenException, Get, Header, Query, BadRequestException } from '@nestjs/common';
import { IsDateString, IsOptional, IsString, IsUUID } from 'class-validator';
import { AuditService } from './audit.service';
import { type AuthUser, CurrentUser } from '../common/decorators';
import { PrismaService } from '../prisma/prisma.service';

class AuditQuery {
  @IsOptional() @IsDateString() from?: string;
  @IsOptional() @IsDateString() to?: string;
  @IsOptional() @IsUUID() actor?: string;
  @IsOptional() @IsString() action?: string;
  @IsOptional() @IsUUID() dataset?: string;
  @IsOptional() @IsString() limit?: string;
  @IsOptional() @IsString() before?: string;
}

const toFilter = (q: AuditQuery) => ({
  from: q.from ? new Date(q.from) : undefined,
  to: q.to ? new Date(q.to) : undefined,
  actorId: q.actor,
  action: q.action,
  datasetId: q.dataset,
});

@Controller('audit')
export class AuditController {
  constructor(
    private readonly audit: AuditService,
    private readonly prisma: PrismaService,
  ) {}

  @Get()
  list(@CurrentUser() user: AuthUser, @Query() q: AuditQuery) {
    const limit = q.limit ? Number(q.limit) : 100;
    if (!Number.isInteger(limit) || limit < 1) throw new BadRequestException('bad limit');
    return this.audit.list(user, toFilter(q), limit, q.before ? BigInt(q.before) : undefined);
  }

  @Get('export.csv')
  @Header('Content-Type', 'text/csv; charset=utf-8')
  @Header('Content-Disposition', 'attachment; filename="audit.csv"')
  export(@CurrentUser() user: AuthUser, @Query() q: AuditQuery) {
    return this.audit.exportCsv(user, toFilter(q));
  }

  /** Admin or any DPO may verify the (global) chain. */
  @Get('verify')
  async verify(@CurrentUser() user: AuthUser) {
    if (!user.isAdmin) {
      const dpo = await this.prisma.membership.count({ where: { userId: user.id, role: 'DPO' } });
      if (!dpo) throw new ForbiddenException('admin or DPO required');
    }
    const r = await this.audit.verify();
    return { ...r, firstBrokenId: r.firstBrokenId?.toString() ?? null };
  }
}
