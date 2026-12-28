import { useEffect, useMemo, useRef, useState, type ReactNode } from 'react';
import { getApiBaseUrl } from '../../api/client';
import { loadStore, type RemoteAutomationStore } from '../ext/remoteAutomation';
import { RemoteAutomationHost } from './remoteAutomationHost';

export interface RemoteAutomationsApi {
  store: RemoteAutomationStore;
  commit: (store: RemoteAutomationStore) => void;
  runNow: (automationId: string) => void;
}

interface BridgeValue {
  automations: RemoteAutomationsApi;
}

import { createContext, useContext } from 'react';

const RemoteAutomationBridgeContext = createContext<BridgeValue | null>(null);

/**
 * Owns the single `RemoteAutomationHost` for the app shell. Rendered inside
 * `DesktopStoreProvider`; keeps the scheduling engine and its persisted store
 * out of the provider's render path (file-size budget) while still exposing
 * it through `useDesktopStore().remoteAutomations`.
 */
export function RemoteAutomationBridge({ children }: { children: ReactNode }) {
  const [store, setStore] = useState<RemoteAutomationStore>(() => loadStore(getApiBaseUrl()));
  const hostRef = useRef<RemoteAutomationHost | null>(null);
  if (!hostRef.current) {
    hostRef.current = new RemoteAutomationHost(
      () => loadStore(getApiBaseUrl()),
      (next) => setStore(next),
    );
  }

  useEffect(() => {
    const host = hostRef.current;
    host?.start();
    return () => host?.stop();
  }, []);

  const automations = useMemo<RemoteAutomationsApi>(
    () => ({
      store,
      commit: (next: RemoteAutomationStore) => hostRef.current?.commit(next),
      runNow: (automationId: string) => hostRef.current?.runNow(automationId),
    }),
    [store],
  );

  const value = useMemo<BridgeValue>(() => ({ automations }), [automations]);
  return (
    <RemoteAutomationBridgeContext.Provider value={value}>
      {children}
    </RemoteAutomationBridgeContext.Provider>
  );
}

export function useRemoteAutomationBridge(): RemoteAutomationsApi {
  const ctx = useContext(RemoteAutomationBridgeContext);
  if (!ctx) {
    throw new Error('useRemoteAutomationBridge must be used inside RemoteAutomationBridge');
  }
  return ctx.automations;
}