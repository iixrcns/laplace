import { createParamDecorator, ExecutionContext, SetMetadata } from '@nestjs/common';
import { OrgRole } from '../generated/prisma/client';

export interface AuthUser {
  id: string;
  email: string;
  isAdmin: boolean;
}

export const IS_PUBLIC = 'isPublic';
export const Public = () => SetMetadata(IS_PUBLIC, true);

export const ADMIN_ONLY = 'adminOnly';
/** Route requires the global is_admin flag. */
export const AdminOnly = () => SetMetadata(ADMIN_ONLY, true);

export const ROLES = 'orgRoles';
export type ScopeSource = 'dataset' | 'table' | 'approval' | 'org';
export interface DatasetScopeOpts {
  /** What the route parameter identifies. Default: dataset. */
  from?: ScopeSource;
  /** Route param name (default `id`). */
  param?: string;
  /** Read the id from the JSON body instead of the route params. */
  body?: boolean;
}
export const SCOPE = 'datasetScope';

/** Require one of `roles` in the organization owning the dataset addressed by the route. */
export const Roles = (...roles: OrgRole[]) => SetMetadata(ROLES, roles);
export const DatasetScope = (opts: DatasetScopeOpts = {}) => SetMetadata(SCOPE, opts);

export const CurrentUser = createParamDecorator((_: unknown, ctx: ExecutionContext): AuthUser => {
  return ctx.switchToHttp().getRequest().user;
});

/** Roles the caller holds in the dataset's org (set by RolesGuard). */
export const CallerRoles = createParamDecorator((_: unknown, ctx: ExecutionContext): Set<OrgRole> => {
  return ctx.switchToHttp().getRequest().callerRoles ?? new Set();
});
