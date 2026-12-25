import { Inject, Injectable, Logger, OnApplicationBootstrap } from '@nestjs/common';
import { APP_CONFIG, type AppConfig } from '../config';
import { PrismaService } from '../prisma/prisma.service';
import { AuthService } from '../auth/auth.service';

/** Creates the first admin from ADMIN_EMAIL/ADMIN_PASSWORD when the user table is empty. */
@Injectable()
export class BootstrapService implements OnApplicationBootstrap {
  private readonly log = new Logger(BootstrapService.name);
  constructor(
    private readonly prisma: PrismaService,
    private readonly auth: AuthService,
    @Inject(APP_CONFIG) private readonly cfg: AppConfig,
  ) {}

  async onApplicationBootstrap() {
    if (!this.cfg.adminEmail || !this.cfg.adminPassword) return;
    if ((await this.prisma.user.count()) > 0) return;
    await this.prisma.user.create({
      data: { email: this.cfg.adminEmail.toLowerCase(), passwordHash: await this.auth.hashPassword(this.cfg.adminPassword), isAdmin: true },
    });
    this.log.log(`bootstrap admin ${this.cfg.adminEmail} created`);
  }
}
