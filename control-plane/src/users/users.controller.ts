import { Body, ConflictException, Controller, Get, NotFoundException, Param, ParseUUIDPipe, Patch, Post } from '@nestjs/common';
import { IsBoolean, IsEmail, IsOptional, IsString, MinLength } from 'class-validator';
import { AdminOnly, type AuthUser, CurrentUser } from '../common/decorators';
import { PrismaService } from '../prisma/prisma.service';
import { AuthService } from '../auth/auth.service';
import { AuditService } from '../audit/audit.service';
import { EngineSyncService } from '../engine/engine-sync.service';

class CreateUserDto {
  @IsEmail() email!: string;
  @IsString() @MinLength(12) password!: string;
  @IsOptional() @IsBoolean() isAdmin?: boolean;
}
class BlockDto {
  @IsBoolean() blocked!: boolean;
}

const publicUser = { id: true, email: true, isAdmin: true, blockedAt: true, createdAt: true } as const;

@AdminOnly()
@Controller('users')
export class UsersController {
  constructor(
    private readonly prisma: PrismaService,
    private readonly auth: AuthService,
    private readonly audit: AuditService,
    private readonly sync: EngineSyncService,
  ) {}

  @Get()
  list() {
    return this.prisma.user.findMany({ select: publicUser, orderBy: { createdAt: 'asc' } });
  }

  @Post()
  async create(@CurrentUser() actor: AuthUser, @Body() dto: CreateUserDto) {
    const email = dto.email.trim().toLowerCase();
    if (await this.prisma.user.findUnique({ where: { email } })) throw new ConflictException('email already registered');
    const user = await this.prisma.user.create({
      data: { email, passwordHash: await this.auth.hashPassword(dto.password), isAdmin: dto.isAdmin ?? false },
      select: publicUser,
    });
    await this.audit.append({ action: 'USER_CREATED', actorId: actor.id, payload: { userId: user.id, email, isAdmin: user.isAdmin } });
    return user;
  }

  @Patch(':id/block')
  async block(@CurrentUser() actor: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Body() dto: BlockDto) {
    const exists = await this.prisma.user.findUnique({ where: { id } });
    if (!exists) throw new NotFoundException();
    const user = await this.prisma.user.update({ where: { id }, data: { blockedAt: dto.blocked ? new Date() : null }, select: publicUser });
    if (dto.blocked) await this.auth.revokeAll(id);
    await this.audit.append({ action: dto.blocked ? 'USER_BLOCKED' : 'USER_UNBLOCKED', actorId: actor.id, payload: { userId: id } });
    await this.sync.pushAuth();
    return user;
  }
}
