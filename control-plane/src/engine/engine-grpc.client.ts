import { Logger, ServiceUnavailableException } from '@nestjs/common';
import * as grpc from '@grpc/grpc-js';
import * as protoLoader from '@grpc/proto-loader';
import {
  Approval, AuthSnapshot, Budget, ClusterStatus, CreateDatasetReq, CreateDatasetResp, type EngineClient,
  EngineEvent, ExplainResp, ImportJob, InferSchemaReq, InferSchemaResp, PolicySnapshot, QueryReq, QueryResp, StartImportReq,
} from './engine-client';
import {
  approvalToProto, authToProto, budgetFromProto, clusterFromProto, columnSpecFromProto, eventFromProto,
  explainFromProto, importJobFromProto, policyToProto, queryReqToProto, queryRespFromProto, startImportToProto, toBig, u64,
} from './grpc-mapping';

export const EXECUTE_QUERY_DEADLINE_MS = 5 * 60_000;
export const DEFAULT_DEADLINE_MS = 10_000;

export interface EngineGrpcOptions {
  addr: string;
  key: string;
  protoPath: string;
  credentials?: grpc.ChannelCredentials;
  /** Watch channel connectivity and fire onReconnect callbacks (default true). */
  monitor?: boolean;
}

export function loadEngineAdminService(protoPath: string): grpc.ServiceClientConstructor {
  const def = protoLoader.loadSync(protoPath, { keepCase: false, longs: String, enums: String, defaults: true, oneofs: true });
  const pkg = grpc.loadPackageDefinition(def) as any;
  return pkg.laplacedb.v1.EngineAdmin;
}

/** Real EngineClient over gRPC (EngineAdmin service). */
export class EngineGrpcClient implements EngineClient {
  private readonly log = new Logger(EngineGrpcClient.name);
  private readonly client: any;
  private readonly key: string;
  private readonly reconnectCbs: (() => void)[] = [];
  private closed = false;

  constructor(opts: EngineGrpcOptions) {
    const Ctor = loadEngineAdminService(opts.protoPath);
    this.key = opts.key;
    this.client = new Ctor(opts.addr, opts.credentials ?? grpc.credentials.createInsecure(), {
      'grpc.keepalive_time_ms': 30_000,
      'grpc.keepalive_permit_without_calls': 1,
    });
    if (opts.monitor !== false) this.watchConnectivity();
  }

  close() {
    this.closed = true;
    this.client.close();
  }
  onModuleDestroy() {
    this.close();
  }

  onReconnect(cb: () => void) {
    this.reconnectCbs.push(cb);
  }

  private watchConnectivity() {
    const channel = this.client.getChannel() as grpc.Channel;
    let last = channel.getConnectivityState(true);
    const step = () => {
      if (this.closed) return;
      try {
        channel.watchConnectivityState(last, Infinity, (err) => {
          if (err || this.closed) return;
          const now = channel.getConnectivityState(true);
          if (now === grpc.connectivityState.READY && last !== grpc.connectivityState.READY) {
            for (const cb of this.reconnectCbs) {
              try { cb(); } catch (e) { this.log.error(`reconnect callback failed: ${e}`); }
            }
          }
          last = now;
          step();
        });
      } catch {
        /* channel closed */
      }
    };
    step();
  }

  private metadata() {
    const md = new grpc.Metadata();
    md.set('x-engine-key', this.key);
    return md;
  }

  private wrap(err: grpc.ServiceError): Error {
    if (err.code === grpc.status.UNAVAILABLE || err.code === grpc.status.DEADLINE_EXCEEDED) {
      return new ServiceUnavailableException(`engine unavailable: ${err.details || err.message}`);
    }
    return new Error(`engine ${grpc.status[err.code] ?? err.code}: ${err.details || err.message}`);
  }

  private unary(method: string, req: unknown, timeoutMs = DEFAULT_DEADLINE_MS): Promise<any> {
    return new Promise((resolve, reject) => {
      this.client[method](req, this.metadata(), { deadline: Date.now() + timeoutMs }, (err: grpc.ServiceError | null, res: unknown) =>
        err ? reject(this.wrap(err)) : resolve(res),
      );
    });
  }

  async createDataset(r: CreateDatasetReq): Promise<CreateDatasetResp> {
    const res = await this.unary('CreateDataset', {
      name: r.name, privacyUnit: r.privacyUnit, epsilonTotalMicro: u64(r.epsilonTotalMicro), deltaTotalPico: u64(r.deltaTotalPico),
      shardCount: r.shardCount, floatGranularity: r.floatGranularity ?? 0.01,
    });
    return { engineId: toBig(res.datasetId) };
  }

  async inferSchema(r: InferSchemaReq): Promise<InferSchemaResp> {
    const res = await this.unary('InferSchema', { sourceUri: r.sourceUri, sampleRows: r.sampleRows ?? 1000 });
    return { columns: (res.columns ?? []).map(columnSpecFromProto) };
  }

  async startImport(r: StartImportReq): Promise<ImportJob> {
    return importJobFromProto(await this.unary('StartImport', startImportToProto(r)));
  }

  async getImportStatus(jobId: string): Promise<ImportJob> {
    return importJobFromProto(await this.unary('GetImportStatus', { jobId }));
  }

  async pushAuth(s: AuthSnapshot): Promise<void> {
    await this.unary('PushAuth', authToProto(s));
  }

  async pushPolicy(s: PolicySnapshot): Promise<void> {
    await this.unary('PushPolicy', policyToProto(s));
  }

  async grantApproval(a: Approval): Promise<void> {
    await this.unary('GrantApproval', approvalToProto(a));
  }

  async executeQuery(r: QueryReq): Promise<QueryResp> {
    const t0 = Date.now();
    const res = await this.unary('ExecuteQuery', queryReqToProto(r), EXECUTE_QUERY_DEADLINE_MS);
    return queryRespFromProto(res, r.queryId, Date.now() - t0);
  }

  async explainPrivacy(r: QueryReq): Promise<ExplainResp> {
    return explainFromProto(await this.unary('ExplainPrivacy', queryReqToProto(r)));
  }

  async getBudget(datasetEngineId: bigint): Promise<Budget> {
    return budgetFromProto(await this.unary('GetBudget', { datasetId: u64(datasetEngineId) }));
  }

  async clusterStatus(): Promise<ClusterStatus> {
    return clusterFromProto(await this.unary('ClusterStatus', {}));
  }

  async *streamEvents(afterSeq: bigint, signal?: AbortSignal): AsyncIterable<EngineEvent> {
    const call = this.client.StreamEvents({ afterSeq: u64(afterSeq) }, this.metadata()) as grpc.ClientReadableStream<unknown>;
    const onAbort = () => call.cancel();
    if (signal?.aborted) onAbort();
    signal?.addEventListener('abort', onAbort, { once: true });
    try {
      for await (const msg of call) yield eventFromProto(msg);
    } catch (err) {
      if (signal?.aborted) return; // cancelled by us
      throw this.wrap(err as grpc.ServiceError);
    } finally {
      signal?.removeEventListener('abort', onAbort);
      call.cancel();
    }
  }
}
