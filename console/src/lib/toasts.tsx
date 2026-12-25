import { createContext, useCallback, useContext, useEffect, useMemo, useRef, useState, type ReactNode } from 'react';
import { io, type Socket } from 'socket.io-client';
import { useQueryClient } from '@tanstack/react-query';
import { t } from '../i18n/en';
import { useAuth } from './auth';
import { getToken } from './session';
import type { WsEvents } from './types';

export interface Toast {
  id: number;
  kind: 'info' | 'success' | 'error';
  text: string;
}
interface ToastApi {
  push: (kind: Toast['kind'], text: string) => void;
}
const ToastCtx = createContext<ToastApi>({ push: () => undefined });
const SocketCtx = createContext<Socket | null>(null);

export const useToast = () => useContext(ToastCtx);
export const useSocket = () => useContext(SocketCtx);

/** Subscribe to a WebSocket event for the lifetime of the component. */
export function useWsEvent<K extends keyof WsEvents>(event: K, handler: (data: WsEvents[K]) => void) {
  const socket = useSocket();
  const ref = useRef(handler);
  useEffect(() => {
    ref.current = handler;
  });
  useEffect(() => {
    if (!socket) return;
    const fn = (d: WsEvents[K]) => ref.current(d);
    // socket.io's typings do not know our event map
    (socket as Socket).on(event, fn as never);
    return () => void (socket as Socket).off(event, fn as never);
  }, [socket, event]);
}

export function ToastProvider({ children }: { children: ReactNode }) {
  const { token, me } = useAuth();
  const qc = useQueryClient();
  const [toasts, setToasts] = useState<Toast[]>([]);
  const [socket, setSocket] = useState<Socket | null>(null);
  const seq = useRef(0);

  const push = useCallback((kind: Toast['kind'], text: string) => {
    const id = ++seq.current;
    setToasts((l) => [...l, { id, kind, text }]);
    setTimeout(() => setToasts((l) => l.filter((x) => x.id !== id)), 7000);
  }, []);

  const userId = me?.id;
  useEffect(() => {
    if (!userId || !token) return;
    const s = io({ path: '/ws', auth: (cb) => cb({ token: getToken() }) });
    setSocket(s);
    return () => {
      s.disconnect();
      setSocket(null);
    };
    // reconnect only when the user changes, not on every silent token refresh
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [userId]);

  useEffect(() => {
    if (!socket) return;
    const on = <T,>(ev: string, fn: (d: T) => void) => socket.on(ev, fn as (...a: unknown[]) => void);
    on('approval.requested', () => {
      push('info', t.toast.approvalRequested);
      void qc.invalidateQueries({ queryKey: ['approvals'] });
    });
    on('approval.decided', (d: WsEvents['approval.decided']) => {
      // The dataset's DPOs get this event too, but only the analyst who asked cares about it.
      if (d.analystId === userId) {
        push(d.decision === 'APPROVED' ? 'success' : 'error', d.decision === 'APPROVED' ? t.toast.approvalApproved : t.toast.approvalRejected);
      }
      void qc.invalidateQueries({ queryKey: ['approvals'] });
    });
    on('import.progress', (d: WsEvents['import.progress']) => {
      push(d.state === 'FAILED' ? 'error' : 'info', `${t.toast.importProgress} ${d.table}: ${d.state}`);
      void qc.invalidateQueries({ queryKey: ['tables', d.datasetId] });
    });
    on('query.executed', (d: WsEvents['query.executed']) => {
      push('info', `${t.toast.queryExecuted}: ${d.status}`);
      void qc.invalidateQueries({ queryKey: ['history'] });
    });
    return () => void socket.removeAllListeners();
  }, [socket, push, qc, userId]);

  const api = useMemo(() => ({ push }), [push]);
  return (
    <ToastCtx.Provider value={api}>
      <SocketCtx.Provider value={socket}>
        {children}
        <div className="toasts" role="status" aria-live="polite">
          {toasts.map((x) => (
            <div key={x.id} className={`toast toast-${x.kind}`}>
              <span>{x.text}</span>
              <button aria-label={t.toast.close} onClick={() => setToasts((l) => l.filter((y) => y.id !== x.id))}>
                ×
              </button>
            </div>
          ))}
        </div>
      </SocketCtx.Provider>
    </ToastCtx.Provider>
  );
}
