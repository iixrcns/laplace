import { Body, Controller, Delete, ForbiddenException, Get, NotFoundException, Param, ParseUUIDPipe, Post, Query } from '@nestjs/common';
import { IsEnum, IsString, IsUUID, MinLength } from 'class-validator';
import { AdminOnly, type AuthUser, CurrentUser } from '../common/decorators';
import { OrgRole } from '../generated/prisma/client';
import { PrismaService } from '../prisma/prisma.service';
import { AuditService } from '../audit/audit.service';
import { EngineSyncService } from '../engine/engine-sync.service';

class CreateOrgDto {
  @IsString() @MinLength(1) name!: string;
}
class AddMemberDto {
  @IsUUID() userId!: string;
  @IsEnum(OrgRole) role!: OrgRole;
}

@Controller('orgs')
export class OrgsController {
  constructor(
    private readonly prisma: PrismaService,
    private readonly audit: AuditService,
    private readonly sync: EngineSyncService,
  ) {}

  /** Admin sees all organizations, others only their own. */
  @Get()
  list(@CurrentUser() user: AuthUser) {
    return this.prisma.organization.findMany({
      where: user.isAdmin ? {} : { memberships: { some: { userId: user.id } } },
      include: { memberships: { select: { userId: true, role: true } } },
    });
  }

  @AdminOnly()
  @Post()
  async create(@CurrentUser() actor: AuthUser, @Body() dto: CreateOrgDto) {
    const org = await this.prisma.organization.create({ data: { name: dto.name } });
    await this.audit.append({ action: 'ORG_CREATED', actorId: actor.id, payload: { orgId: org.id, name: org.name } });
    return org;
  }

  /** Members with e-mail and roles. Visible to the global admin and to OWNER/DPO of the organization. */
  @Get(':id/members')
  async members(@CurrentUser() user: AuthUser, @Param('id', ParseUUIDPipe) id: string) {
    if (!user.isAdmin) {
      const staff = await this.prisma.membership.count({ where: { orgId: id, userId: user.id, role: { in: ['OWNER', 'DPO'] } } });
      if (!staff) throw new ForbiddenException('only OWNER, DPO or admin');
    }
    const ms = await this.prisma.membership.findMany({ where: { orgId: id }, select: { role: true, user: { select: { id: true, email: true, blockedAt: true } } }, orderBy: { user: { email: 'asc' } } });
    const byUser = new Map<string, { userId: string; email: string; blocked: boolean; roles: OrgRole[] }>();
    for (const m of ms) {
      const e = byUser.get(m.user.id) ?? { userId: m.user.id, email: m.user.email, blocked: !!m.user.blockedAt, roles: [] };
      e.roles.push(m.role);
      byUser.set(m.user.id, e);
    }
    return [...byUser.values()];
  }

  @AdminOnly()
  @Post(':id/members')
  async addMember(@CurrentUser() actor: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Body() dto: AddMemberDto) {
    if (!(await this.prisma.organization.findUnique({ where: { id } })) || !(await this.prisma.user.findUnique({ where: { id: dto.userId } }))) {
      throw new NotFoundException();
    }
    const m = await this.prisma.membership.upsert({
      where: { userId_orgId_role: { userId: dto.userId, orgId: id, role: dto.role } },
      create: { userId: dto.userId, orgId: id, role: dto.role },
      update: {},
    });
    await this.audit.append({ action: 'MEMBER_ADDED', actorId: actor.id, payload: { orgId: id, userId: dto.userId, role: dto.role } });
    await this.sync.pushAuth();
    return m;
  }

  /** Without ?role removes all roles of the user in the org. */
  @AdminOnly()
  @Delete(':id/members/:uid')
  async removeMember(
    @CurrentUser() actor: AuthUser,
    @Param('id', ParseUUIDPipe) id: string,
    @Param('uid', ParseUUIDPipe) uid: string,
    @Query('role') role?: OrgRole,
  ) {
    const r = await this.prisma.membership.deleteMany({ where: { orgId: id, userId: uid, ...(role ? { role } : {}) } });
    await this.audit.append({ action: 'MEMBER_REMOVED', actorId: actor.id, payload: { orgId: id, userId: uid, role: role ?? null } });
    await this.sync.pushAuth();
    return { removed: r.count };
  }
}
