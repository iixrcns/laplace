import { Injectable, Logger } from '@nestjs/common';
import { JwtService } from '@nestjs/jwt';
import { OnGatewayConnection, WebSocketGateway, WebSocketServer } from '@nestjs/websockets';
import type { Server, Socket } from 'socket.io';
import { PrismaService } from '../prisma/prisma.service';

export type WsEvent = 'approval.requested' | 'approval.decided' | 'import.progress' | 'query.executed';

/**
 * socket.io at path /ws. Client connects with `io(url, { path: '/ws', auth: { token: <access JWT> } })`.
 * Rooms: user:<id> (everyone), dpo:<datasetId> and owner:<datasetId> for staff of the dataset's org.
 */
@Injectable()
@WebSocketGateway({ path: '/ws', cors: { origin: true, credentials: true } })
export class NotificationsGateway implements OnGatewayConnection {
  private readonly log = new Logger(NotificationsGateway.name);
  @WebSocketServer() server!: Server;

  constructor(
    private readonly jwt: JwtService,
    private readonly prisma: PrismaService,
  ) {}

  async handleConnection(client: Socket) {
    try {
      const token = (client.handshake.auth?.token as string | undefined) ?? '';
      const payload = await this.jwt.verifyAsync<{ sub: string }>(token);
      const user = await this.prisma.user.findUnique({ where: { id: payload.sub } });
      if (!user || user.blockedAt) throw new Error('blocked');
      await client.join(`user:${user.id}`);
      const ms = await this.prisma.membership.findMany({
        where: { userId: user.id, role: { in: ['DPO', 'OWNER'] } },
        select: { role: true, org: { select: { datasets: { select: { id: true } } } } },
      });
      for (const m of ms) {
        for (const d of m.org.datasets) await client.join(`${m.role === 'DPO' ? 'dpo' : 'owner'}:${d.id}`);
      }
    } catch {
      client.disconnect(true);
    }
  }

  emit(event: WsEvent, rooms: string[], data: unknown) {
    if (!this.server || rooms.length === 0) return;
    this.server.to(rooms).emit(event, JSON.parse(JSON.stringify(data, (_k, v) => (typeof v === 'bigint' ? v.toString() : v))));
  }
}
