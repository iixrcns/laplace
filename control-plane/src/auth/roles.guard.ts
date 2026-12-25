import { CanActivate, ExecutionContext, ForbiddenException, Injectable } from '@nestjs/common';
import { Reflector } from '@nestjs/core';
import { ADMIN_ONLY, DatasetScopeOpts, ROLES, SCOPE } from '../common/decorators';
import { OrgRole } from '../generated/prisma/client';
import { RolesService } from './roles.service';

/**
 * Decides access by the caller's role in the org that owns the dataset from the route.
 *  - @AdminOnly(): requires user.isAdmin.
 *  - @Roles(...) + optional @DatasetScope(): needs one of the roles in the org behind the dataset
 *    (or table/approval/org) named by the route param or body field. If ANALYST is the only role
 *    that matches, a dataset_grant is needed too.
 * The global admin does NOT get past dataset roles. Admins manage users and orgs, not protected data.
 * An unknown id and a missing membership both give 403, so you can't probe what exists.
 */
@Injectable()
export class RolesGuard implements CanActivate {
  constructor(
    private readonly reflector: Reflector,
    private readonly roles: RolesService,
  ) {}

  async canActivate(ctx: ExecutionContext): Promise<boolean> {
    if (ctx.getType() !== 'http') return true;
    const targets = [ctx.getHandler(), ctx.getClass()];
    const adminOnly = this.reflector.getAllAndOverride<boolean>(ADMIN_ONLY, targets);
    const required = this.reflector.getAllAndOverride<OrgRole[] | undefined>(ROLES, targets);
    if (!adminOnly && !required) return true;

    const req = ctx.switchToHttp().getRequest();
    const user = req.user as { id: string; isAdmin: boolean } | undefined;
    if (!user) throw new ForbiddenException();
    if (adminOnly) {
      if (!user.isAdmin) throw new ForbiddenException('admin only');
      return true;
    }

    const opts = this.reflector.getAllAndOverride<DatasetScopeOpts | undefined>(SCOPE, targets) ?? {};
    const source = opts.from ?? 'dataset';
    const key = opts.param ?? (opts.body ? (source === 'org' ? 'orgId' : 'datasetId') : 'id');
    const id: unknown = opts.body ? req.body?.[key] : req.params?.[key];
    if (typeof id !== 'string' || !/^[0-9a-f-]{36}$/i.test(id)) throw new ForbiddenException();

    const target = await this.roles.resolve(source, id);
    if (!target) throw new ForbiddenException(); // do not reveal existence
    const access = await this.roles.access(user.id, target.orgId, target.datasetId);
    const matching = required!.filter((r) => access.roles.has(r));
    if (matching.length === 0) throw new ForbiddenException('insufficient role');
    if (matching.every((r) => r === 'ANALYST') && target.datasetId && !access.granted) {
      throw new ForbiddenException('no grant for this dataset');
    }
    req.callerRoles = access.roles;
    req.callerGranted = access.granted;
    req.scope = target;
    return true;
  }
}
