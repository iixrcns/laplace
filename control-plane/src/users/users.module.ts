import { Module } from '@nestjs/common';
import { UsersController } from './users.controller';
import { BootstrapService } from './bootstrap.service';

@Module({ controllers: [UsersController], providers: [BootstrapService] })
export class UsersModule {}
