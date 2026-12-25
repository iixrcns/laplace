import { Module } from '@nestjs/common';
import { EngineEventsService } from './engine-events.service';
import { QueriesController } from './queries.controller';
import { QueriesService } from './queries.service';

@Module({ controllers: [QueriesController], providers: [QueriesService, EngineEventsService], exports: [QueriesService] })
export class QueriesModule {}
