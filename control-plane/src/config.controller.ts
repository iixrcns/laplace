import { Controller, Get, Inject } from '@nestjs/common';
import { Public } from './common/decorators';
import { APP_CONFIG, type AppConfig } from './config';

/** Public, non-secret settings the console needs (e.g. the psql connection example). */
@Controller('config')
export class ConfigController {
  constructor(@Inject(APP_CONFIG) private readonly cfg: AppConfig) {}

  @Public()
  @Get()
  get() {
    return { enginePgHost: this.cfg.enginePgHost, enginePgPort: this.cfg.enginePgPort };
  }
}
