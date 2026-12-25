import { Global, Module } from '@nestjs/common';
import { ConfigController } from './config.controller';
import { APP_CONFIG, loadConfig } from './config';

@Global()
@Module({
  controllers: [ConfigController],
  providers: [{ provide: APP_CONFIG, useFactory: () => loadConfig() }],
  exports: [APP_CONFIG],
})
export class AppConfigModule {}
