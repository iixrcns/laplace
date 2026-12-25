import { Body, Controller, Delete, Get, HttpCode, Param, ParseUUIDPipe, Post } from '@nestjs/common';
import { IsInt, IsOptional, IsString, Max, Min, MinLength } from 'class-validator';
import { type AuthUser, CurrentUser } from '../common/decorators';
import { TokensService } from './tokens.service';

class CreateTokenDto {
  @IsString() @MinLength(1) name!: string;
  @IsOptional() @IsInt() @Min(1) @Max(365) expiresInDays?: number;
}

@Controller('tokens')
export class TokensController {
  constructor(private readonly tokens: TokensService) {}

  @Get()
  list(@CurrentUser() u: AuthUser) {
    return this.tokens.list(u.id);
  }

  @Post()
  create(@CurrentUser() u: AuthUser, @Body() dto: CreateTokenDto) {
    return this.tokens.create(u.id, dto.name, dto.expiresInDays ?? 90);
  }

  @Delete(':id')
  @HttpCode(204)
  async revoke(@CurrentUser() u: AuthUser, @Param('id', ParseUUIDPipe) id: string) {
    await this.tokens.revoke(u.id, id);
  }
}
