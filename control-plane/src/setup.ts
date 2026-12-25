import { INestApplication, ValidationPipe } from '@nestjs/common';
import cookieParser from 'cookie-parser';
import { installBigIntJson } from './common/bigint';

/** Shared by main.ts and e2e tests. */
export function configureApp(app: INestApplication, corsOrigin: string) {
  installBigIntJson();
  app.setGlobalPrefix('api', { exclude: ['metrics'] });
  app.use(cookieParser());
  app.useGlobalPipes(new ValidationPipe({ whitelist: true, forbidNonWhitelisted: true, transform: true }));
  app.enableCors({ origin: corsOrigin, credentials: true });
}
