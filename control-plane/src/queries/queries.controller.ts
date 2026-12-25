import { Body, Controller, Get, HttpCode, Param, ParseUUIDPipe, Post, Query } from '@nestjs/common';
import { IsBoolean, IsInt, IsOptional, IsString, IsUUID, Max, Min, MaxLength } from 'class-validator';
import { Transform } from 'class-transformer';
import { OrgRole } from '../generated/prisma/client';
import { type AuthUser, CurrentUser, Roles } from '../common/decorators';
import { QueriesService } from './queries.service';

class QueryDto {
  @IsString() @MaxLength(100_000) sql!: string;
  /** epsilon x 10^6; omitted = policy default */
  @IsOptional() @IsInt() @Min(1) epsilonMicro?: number;
  @IsOptional() @IsUUID() approvalId?: string;
}
class HistoryQuery {
  @IsOptional() @IsUUID() dataset?: string;
  @IsOptional() @Transform(({ value }) => value === 'true' || value === true) @IsBoolean() mine?: boolean;
  @IsOptional() @Transform(({ value }) => Number(value)) @IsInt() @Min(1) @Max(500) limit?: number;
}

@Controller()
export class QueriesController {
  constructor(private readonly queries: QueriesService) {}

  @Post('datasets/:id/query')
  @HttpCode(200)
  @Roles(OrgRole.ANALYST)
  run(@CurrentUser() user: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Body() dto: QueryDto) {
    return this.queries.run({ user, datasetId: id, ...dto });
  }

  @Post('datasets/:id/explain')
  @HttpCode(200)
  @Roles(OrgRole.ANALYST)
  explain(@CurrentUser() user: AuthUser, @Param('id', ParseUUIDPipe) id: string, @Body() dto: QueryDto) {
    return this.queries.explain({ user, datasetId: id, sql: dto.sql, epsilonMicro: dto.epsilonMicro });
  }

  @Get('queries')
  history(@CurrentUser() user: AuthUser, @Query() q: HistoryQuery) {
    return this.queries.history(user, q);
  }
}
