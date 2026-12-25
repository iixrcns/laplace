import { Injectable } from '@nestjs/common';
import { collectDefaultMetrics, Counter, Histogram, Registry } from 'prom-client';

@Injectable()
export class MetricsService {
  readonly registry = new Registry();
  readonly httpRequests: Counter<'method' | 'route' | 'status'>;
  readonly httpDuration: Histogram<'method' | 'route'>;
  readonly queries: Counter<'status'>;
  readonly approvals: Counter<'decision'>;
  readonly auditEvents: Counter<'action'>;

  constructor() {
    collectDefaultMetrics({ register: this.registry, prefix: 'ldb_cp_' });
    this.httpRequests = new Counter({ name: 'ldb_cp_http_requests_total', help: 'HTTP requests', labelNames: ['method', 'route', 'status'], registers: [this.registry] });
    this.httpDuration = new Histogram({ name: 'ldb_cp_http_request_duration_seconds', help: 'HTTP latency', labelNames: ['method', 'route'], registers: [this.registry] });
    this.queries = new Counter({ name: 'ldb_cp_queries_total', help: 'Queries run via console', labelNames: ['status'], registers: [this.registry] });
    this.approvals = new Counter({ name: 'ldb_cp_approvals_total', help: 'Approval decisions', labelNames: ['decision'], registers: [this.registry] });
    this.auditEvents = new Counter({ name: 'ldb_cp_audit_events_total', help: 'Audit events appended', labelNames: ['action'], registers: [this.registry] });
  }
}
