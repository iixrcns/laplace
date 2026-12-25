import { Body, Controller, Get, HttpCode, Param, ParseUUIDPipe, Post, Query } from '@nestjs/common';
import { IsEnum, IsOptional, IsString, MaxLength } from 'class-validator';
import { ApprovalStatus, OrgRole } from '../generated/prisma/client';
import { type AuthUser, CurrentUser, DatasetScope, Roles } from '../common/decorators';
import { ApprovalsService } from './approvals.service';

class DecisionDto {
  @IsOptional() @IsString() @MaxLength(2000) comment?: string;
}
class ListQuery {
  @IsOptional() @IsEnum(ApprovalStatus) status?: ApprovalStatus;
}

@Controller('approvals')
export class ApprovalsController {
  constructor(private readonly approvals: ApprovalsService) {}

  @Get()
  list(@CurrentUser() u: AuthUser, @Query() q: ListQuery) {
    return this.approvals.list(u, q.status);
  }

  @Post(':id/approve')
  @HttpCode(200)
  @DatasetScope({ from: 'approval' })
  @Roles(OrgRole.DPO)
  approve(@CurrentUser() u: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Body() dto: DecisionDto) {
    return this.approvals.decide(u, id, 'APPROVED', dto.comment);
  }

  @Post(':id/reject')
  @HttpCode(200)
  @DatasetScope({ from: 'approval' })
  @Roles(OrgRole.DPO)
  reject(@CurrentUser() u: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Body() dto: DecisionDto) {
    return this.approvals.decide(u, id, 'REJECTED', dto.comment);
  }
}
