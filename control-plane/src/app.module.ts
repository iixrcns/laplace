import { Module } from '@nestjs/common';
import { APP_INTERCEPTOR } from '@nestjs/core';
import { AppConfigModule } from './config.module';
import { PrismaModule } from './prisma/prisma.module';
import { MetricsModule } from './metrics/metrics.module';
import { AuditModule } from './audit/audit.module';
import { EngineModule } from './engine/engine.module';
import { NotificationsModule } from './notifications/notifications.module';
import { AuthModule } from './auth/auth.module';
import { UsersModule } from './users/users.module';
import { OrgsModule } from './orgs/orgs.module';
import { DatasetsModule } from './datasets/datasets.module';
import { TokensModule } from './tokens/tokens.module';
import { ApprovalsModule } from './approvals/approvals.module';
import { QueriesModule } from './queries/queries.module';
import { ClusterModule } from './cluster/cluster.module';
import { HttpMetricsInterceptor } from './metrics/http-metrics.interceptor';

@Module({
  imports: [
    AppConfigModule, PrismaModule, MetricsModule, AuditModule, EngineModule, NotificationsModule, AuthModule,
    UsersModule, OrgsModule, DatasetsModule, TokensModule, ApprovalsModule, QueriesModule, ClusterModule,
  ],
  providers: [{ provide: APP_INTERCEPTOR, useClass: HttpMetricsInterceptor }],
})
export class AppModule {}
