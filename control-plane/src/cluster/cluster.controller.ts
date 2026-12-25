import { Controller, Get, Inject } from '@nestjs/common';
import { AdminOnly } from '../common/decorators';
import { ENGINE_CLIENT, type EngineClient } from '../engine/engine-client';

@Controller('cluster')
export class ClusterController {
  constructor(@Inject(ENGINE_CLIENT) private readonly engine: EngineClient) {}

  @AdminOnly()
  @Get()
  status() {
    return this.engine.clusterStatus();
  }
}
