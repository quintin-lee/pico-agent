import { useCallback, useEffect, useState } from 'react';
import { extSource } from '../ext/extSource';
import type { ModelItem } from '../ext/extTypes';

export interface TurnModels {
  models: ModelItem[];
  defaultProvider: string;
  defaultModel: string;
  reasoningEffort: string;
  loading: boolean;
  reload: () => void;
}

/**
 * Loads the turn-scoped model catalog (provider/model pairs plus the active
 * reasoning effort) from the local app-server host, mirroring the TUI's
 * /model and /effort pickers. Remote connections fall back to empty lists so
 * the composer simply hides the selects.
 */
export function useTurnModels(
  enabled: boolean,
  threadId: string | null,
): TurnModels {
  const [models, setModels] = useState<ModelItem[]>([]);
  const [defaultProvider, setDefaultProvider] = useState('');
  const [defaultModel, setDefaultModel] = useState('');
  const [reasoningEffort, setReasoningEffort] = useState('auto');
  const [loading, setLoading] = useState(false);
  const [tick, setTick] = useState(0);

  const reload = useCallback(() => setTick((t) => t + 1), []);

  useEffect(() => {
    if (!enabled || !threadId) {
      setModels([]);
      return;
    }
    let cancelled = false;
    setLoading(true);
    void (async () => {
      try {
        const [modelRes, cfgRes] = await Promise.all([
          extSource.listModels(),
          extSource.readConfig({ threadId }),
        ]);
        if (cancelled) return;
        setModels(Array.isArray(modelRes.models) ? modelRes.models : []);
        setDefaultProvider(modelRes.defaultProvider ?? '');
        setDefaultModel(modelRes.defaultModel ?? '');
        const eff = cfgRes.reasoningEffort;
        setReasoningEffort(typeof eff === 'string' && eff ? eff : 'auto');
      } catch {
        if (!cancelled) {
          setModels([]);
          setReasoningEffort('auto');
        }
      } finally {
        if (!cancelled) setLoading(false);
      }
    })();
    return () => {
      cancelled = true;
    };
  }, [enabled, threadId, tick]);

  return { models, defaultProvider, defaultModel, reasoningEffort, loading, reload };
}