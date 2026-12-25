import { Global, Module } from '@nestjs/common';
import { ENGINE_CLIENT } from './engine-client';
import { EngineClientStub } from './engine-client.stub';
import { EngineGrpcClient } from './engine-grpc.client';
import { EngineSyncService } from './engine-sync.service';
import { APP_CONFIG, type AppConfig } from '../config';

@Global()
@Module({
  providers: [
    {
      provide: ENGINE_CLIENT,
      inject: [APP_CONFIG],
      useFactory: (cfg: AppConfig) => {
        if (cfg.engineStub) return new EngineClientStub();
        return new EngineGrpcClient({ addr: cfg.engineAddr, key: cfg.engineKey, protoPath: cfg.engineProtoPath });
      },
    },
    EngineSyncService,
  ],
  exports: [ENGINE_CLIENT, EngineSyncService],
})
export class EngineModule {}
