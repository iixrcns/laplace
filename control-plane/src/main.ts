import 'dotenv/config';
import 'reflect-metadata';
import { NestFactory } from '@nestjs/core';
import { AppModule } from './app.module';
import { loadConfig } from './config';
import { configureApp } from './setup';

async function bootstrap() {
  const cfg = loadConfig();
  const app = await NestFactory.create(AppModule);
  configureApp(app, cfg.corsOrigin);
  app.enableShutdownHooks();
  await app.listen(cfg.port);
}
void bootstrap();
