import { resolve } from 'node:path';

export interface AppConfig {
  port: number;
  jwtAccessSecret: string;
  jwtAccessTtl: string;
  refreshTtlDays: number;
  cookieSecure: boolean;
  corsOrigin: string;
  adminEmail?: string;
  adminPassword?: string;
  engineStub: boolean;
  engineAddr: string;
  engineKey: string;
  engineProtoPath: string;
  enginePgHost: string;
  enginePgPort: number;
  uploadDir: string;
  approvalTtlHours: number;
}

export const APP_CONFIG = Symbol('APP_CONFIG');

export function loadConfig(env: NodeJS.ProcessEnv = process.env): AppConfig {
  const secret = env.JWT_ACCESS_SECRET ?? '';
  if (secret.length < 32) throw new Error('JWT_ACCESS_SECRET must be at least 32 characters');
  return {
    port: Number(env.PORT ?? 3000),
    jwtAccessSecret: secret,
    jwtAccessTtl: env.JWT_ACCESS_TTL ?? '15m',
    refreshTtlDays: Number(env.REFRESH_TTL_DAYS ?? 7),
    cookieSecure: env.COOKIE_SECURE === 'true',
    corsOrigin: env.CORS_ORIGIN ?? 'http://localhost:5173',
    adminEmail: env.ADMIN_EMAIL,
    adminPassword: env.ADMIN_PASSWORD,
    engineStub: (env.ENGINE_STUB ?? 'true') === 'true',
    engineAddr: env.ENGINE_ADDR ?? 'localhost:50051',
    engineKey: env.ENGINE_KEY ?? '',
    engineProtoPath: env.ENGINE_PROTO_PATH ?? resolve(process.cwd(), '../engine/proto/engine_admin.proto'),
    enginePgHost: env.ENGINE_PG_HOST ?? 'localhost',
    enginePgPort: Number(env.ENGINE_PG_PORT ?? 5433),
    uploadDir: env.UPLOAD_DIR ?? './uploads',
    approvalTtlHours: Number(env.APPROVAL_TTL_HOURS ?? 24),
  };
}
