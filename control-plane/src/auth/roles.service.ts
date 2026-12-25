import { Injectable } from '@nestjs/common';
import { OrgRole } from '../generated/prisma/client';
import { PrismaService } from '../prisma/prisma.service';
import { ScopeSource } from '../common/decorators';

export interface Access {
  roles: Set<OrgRole>;
  granted: boolean;
}

/** Resolves "which dataset does this route talk about" and "what may this user do there". */
@Injectable()
export class RolesService {
  constructor(private readonly prisma: PrismaService) {}

  /** Returns [datasetId, orgId] or null when the referenced entity does not exist. */
  async resolve(source: ScopeSource, id: string): Promise<{ datasetId: string | null; orgId: string } | null> {
    switch (source) {
      case 'org':
        return (await this.prisma.organization.findUnique({ where: { id } })) ? { datasetId: null, orgId: id } : null;
      case 'dataset': {
        const d = await this.prisma.dataset.findUnique({ where: { id }, select: { id: true, orgId: true } });
        return d ? { datasetId: d.id, orgId: d.orgId } : null;
      }
      case 'table': {
        const t = await this.prisma.datasetTable.findUnique({ where: { id }, select: { dataset: { select: { id: true, orgId: true } } } });
        return t ? { datasetId: t.dataset.id, orgId: t.dataset.orgId } : null;
      }
      case 'approval': {
        const a = await this.prisma.approvalRequest.findUnique({ where: { id }, select: { dataset: { select: { id: true, orgId: true } } } });
        return a ? { datasetId: a.dataset.id, orgId: a.dataset.orgId } : null;
      }
    }
  }

  async access(userId: string, orgId: string, datasetId: string | null): Promise<Access> {
    const ms = await this.prisma.membership.findMany({ where: { userId, orgId }, select: { role: true } });
    const granted = datasetId ? !!(await this.prisma.datasetGrant.findUnique({ where: { datasetId_userId: { datasetId, userId } } })) : false;
    return { roles: new Set(ms.map((m) => m.role)), granted };
  }
}
