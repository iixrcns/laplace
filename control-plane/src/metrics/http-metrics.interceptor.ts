import { CallHandler, ExecutionContext, Injectable, NestInterceptor } from '@nestjs/common';
import { Observable, tap } from 'rxjs';
import { MetricsService } from './metrics.service';

@Injectable()
export class HttpMetricsInterceptor implements NestInterceptor {
  constructor(private readonly m: MetricsService) {}

  intercept(ctx: ExecutionContext, next: CallHandler): Observable<unknown> {
    if (ctx.getType() !== 'http') return next.handle();
    const req = ctx.switchToHttp().getRequest();
    const res = ctx.switchToHttp().getResponse();
    const end = this.m.httpDuration.startTimer();
    const done = (status: number) => {
      const route = req.route?.path ?? 'unmatched';
      end({ method: req.method, route });
      this.m.httpRequests.inc({ method: req.method, route, status: String(status) });
    };
    return next.handle().pipe(
      tap({ next: () => done(res.statusCode), error: (e) => done(e?.status ?? 500) }),
    );
  }
}
