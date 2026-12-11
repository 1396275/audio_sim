import { createContext, memo, useContext, useEffect, useRef, useState } from 'react';
import type { NodeProps } from '@xyflow/react';
import { Bridge, type AudioModuleStatus, type CanPoint, type CanSignal, type CanState, type RawPort } from './Bridge';
import { GRAPH_CAN_INPUT, GRAPH_DBC_DECODER, GRAPH_CAN_DISPLAY, GRAPH_CAN_RESAMPLER, GRAPH_WAV_RECORDER } from './BuiltinNodes';
import { CanPlot } from './CanWorkspace';
import { NodeHandle, NodeHeader, useNodeCollapsed, useNodeDelete } from './NodeUtils';
import ValueBox from './ValueBox';
import './CanGraphNode.css';

export const CanSetupContext = createContext<(() => void) | undefined>(undefined);

interface Settings { channel?: number; signalKey?: string; method?: 'hold' | 'linear'; delayMs?: number; lowPassHz?: number; maxAgeMs?: number; }
function readSettings(text?: string): Settings {
  try {
    const parsed = JSON.parse(text ?? '{}');
    return parsed && typeof parsed === 'object' && !Array.isArray(parsed) ? parsed : {};
  } catch { return {}; }
}

function useCanState() {
  const [state, setState] = useState<CanState>();
  useEffect(() => Bridge.onCanState(setState), []);
  return state;
}

function useCatalog() {
  const [catalog, setCatalog] = useState<CanSignal[]>([]);
  useEffect(() => Bridge.onCanCatalog(setCatalog), []);
  return catalog;
}

const titles = {
  [GRAPH_CAN_INPUT]: 'CAN INPUT', [GRAPH_DBC_DECODER]: 'DBC DECODER', [GRAPH_CAN_DISPLAY]: 'CAN DISPLAY',
  [GRAPH_CAN_RESAMPLER]: 'CAN RESAMPLER', [GRAPH_WAV_RECORDER]: 'WAV RECORDER',
} as Record<number, string>;
const portColor = (port: RawPort) => port.type === 'can-frames' ? 'var(--can-frames)' : port.type === 'can-signal' ? 'var(--can)' : 'var(--audio)';
const displayLabel = (type: number, p: RawPort) => {
  if (type !== GRAPH_CAN_RESAMPLER || p.type === 'can-signal') return p.label;
  if (p.direction === 'input') return 'Sync audio in';
  return p.label === 'Audio Out 2' ? 'Aligned audio out' : 'CAN PCM out';
};

function CanInputPanel({ settings, patch }: { settings: Settings; patch: (settings: Settings) => void }) {
  const state = useCanState();
  const openSetup = useContext(CanSetupContext);
  const channel = settings.channel === 1 ? 1 : 0;
  const port = state?.channels[channel];
  const listening = state?.link === 'listening';
  return <>
    <div className="can-node-row">
      <label>Channel
        <select aria-label="CAN input channel" value={channel} onChange={e => patch({ channel: Number(e.target.value) })}>
          <option value={0}>CAN0</option><option value={1}>CAN1</option>
        </select>
      </label>
      <button onClick={openSetup} disabled={!openSetup}>CAN Setup</button>
    </div>
    <div className="can-node-row">
      <span className="can-node-muted">{listening && port?.enabled ? `Listening · ${port.frames.toLocaleString()} frames`
        : state?.link === 'opening' ? 'Connecting…' : state?.link === 'closing' ? 'Disconnecting…'
          : port?.enabled === false ? 'Channel disabled' : 'Disconnected'}</span>
      <button className="can-node-action" disabled={!state || (!listening && !port?.enabled) || state.link === 'opening' || state.link === 'closing'}
        onClick={() => Bridge.canAction(listening ? 'disconnect' : 'connect')}>
        {listening ? 'Disconnect' : 'Connect'}
      </button>
    </div>
    {state?.message && <p role="status" className="can-node-muted">{state.message}</p>}
  </>;
}

function DecoderPanel({ settings, status, patch }: { settings: Settings; status?: AudioModuleStatus; patch: (settings: Settings) => void }) {
  const state = useCanState(), catalog = useCatalog();
  const [filter, setFilter] = useState('');
  const channel = status?.canChannel ?? -1;
  const query = filter.trim().toLowerCase();
  const available = catalog.filter(item => item.channel === channel && (item.key === settings.signalKey
    || !query || (item.message + ' ' + item.name + ' ' + item.id).toLowerCase().includes(query)));
  const port = state?.channels[channel];
  return <>
    <div className="can-node-row">
      <span className="can-node-muted" title={port?.dbc}>{port?.dbc?.split(/[\\/]/).pop() || (channel < 0 ? 'Connect CAN Frames' : 'No DBC loaded')}</span>
      <button onClick={() => Bridge.canAction('chooseDbc', { channel })} disabled={channel < 0 || !state
        || state.recording.phase === 'recording' || state.recording.phase === 'finishing'}>Load DBC</button>
    </div>
    {port?.dbcError && <p role="alert" className="can-node-error">{port.dbcError}</p>}
    {channel >= 0 && <>
      <input aria-label="Filter DBC signals" value={filter} onChange={e => setFilter(e.target.value)} placeholder="Find a DBC signal" />
      <select aria-label="DBC signal" value={available.some(s => s.key === settings.signalKey) ? settings.signalKey : ''}
        onChange={e => patch({ signalKey: e.target.value })}>
        <option value="">Select a DBC signal</option>
        {available.map(signal => <option key={signal.key} value={signal.key}>{signal.message}.{signal.name} {signal.unit && `(${signal.unit})`}</option>)}
      </select>
    </>}
  </>;
}

function CanDisplayPanel({ status }: { status?: AudioModuleStatus }) {
  const catalog = useCatalog();
  const [span, setSpan] = useState(10);
  const [trace, setTrace] = useState<{ origin: number; now: number; points: CanPoint[] }>({ origin: 0, now: 0, points: [] });
  const last = useRef({ key: '', generation: 0 });
  useEffect(() => {
    if (!status) return;
    const key = status.canKey ?? '', generation = status.canGeneration ?? 0;
    const changed = key !== last.current.key || generation !== last.current.generation;
    last.current = { key, generation };
    const received = status.canPoints ?? [];
    if (!changed && !received.length && !key) return;
    setTrace(previous => {
      const prior = changed ? [] : previous.points;
      const origin = (changed ? received[0]?.[0] : previous.origin || received[0]?.[0]) ?? 0;
      if (!origin || !key) return { origin: 0, now: 0, points: [] };
      const points = [...prior];
      for (const [absoluteTime, value] of received) {
        const next: CanPoint = [key, absoluteTime - origin, value, generation];
        const previousPoint = points[points.length - 1];
        if (!previousPoint || next[1] > previousPoint[1]) points.push(next);
        else if (next[1] === previousPoint[1]) points[points.length - 1] = next;
      }
      const now = Math.max(0, (status.canNow ?? origin) - origin);
      const from = points.findIndex(point => point[1] >= now - 60e6);
      return { origin, now, points: from < 0 ? points.slice(-1) : points.slice(Math.max(from, points.length - 4096)) };
    });
  }, [status]);
  const signal = catalog.find(item => item.key === status?.canKey);
  if (!signal) return <p className="can-node-muted" role="status">Connect the decoder’s CAN Signal port.</p>;
  return <>
    <CanPlot signal={signal} points={trace.points} nowUs={trace.now} span={span} colour="--can" />
    <div className="can-node-row"><span className="can-node-muted">Time span</span>
      <select aria-label="CAN display time span" value={span} onChange={e => setSpan(Number(e.target.value))}>
        {[5, 10, 30, 60].map(s => <option key={s} value={s}>{s} s</option>)}
      </select>
    </div>
  </>;
}

function ResamplerPanel({ settings, status, patch }: { settings: Settings; status?: AudioModuleStatus; patch: (settings: Settings) => void }) {
  return <>
    <label className="can-node-field">Interpolation
      <select value={settings.method === 'linear' ? 'linear' : 'hold'} onChange={e => patch({ method: e.target.value as Settings['method'] })}>
        <option value="hold">Sample and hold</option><option value="linear">Linear</option>
      </select>
    </label>
    <div className="can-node-grid">
      <div>Alignment delay <ValueBox value={settings.delayMs ?? 100} min={0} max={2000} step={1} width={74}
        format={value => `${value} ms`} onCommit={delayMs => patch({ delayMs })} accent="var(--can)" /></div>
      <div>Low-pass <ValueBox value={settings.lowPassHz ?? 0} min={0} max={1000} step={0.1} width={74}
        format={value => value ? `${value} Hz` : 'Off'} onCommit={lowPassHz => patch({ lowPassHz })} accent="var(--can)" /></div>
      <div>Max signal age <ValueBox value={settings.maxAgeMs ?? 1000} min={1} max={10000} step={1} width={74}
        format={value => `${value} ms`} onCommit={maxAgeMs => patch({ maxAgeMs })} accent="var(--can)" /></div>
    </div>
    <div className="can-node-row">
      <span className="can-node-muted">{status?.sampleRate ? `${status.sampleRate.toLocaleString()} Hz · ` : ''}
        {status?.canHardwareTime ? 'Capture clock' : 'Graph clock'}</span>
      <strong>{status?.canValid ? Number(status.canPcm?.toPrecision(7)) : 'Waiting for CAN'}</strong>
    </div>
    <p className="can-node-muted">Route Aligned audio out and CAN PCM out to separate Mux inputs.</p>
  </>;
}

function RecorderPanel({ id, status, disabled }: { id: string; status?: AudioModuleStatus; disabled: boolean }) {
  const wav = status?.wav;
  const phase = wav?.phase ?? 'idle';
  return <>
    <div className="can-node-row">
      <span className="can-node-muted">{status?.inputChannels ? `${status.inputChannels} ch · ${status.sampleRate.toLocaleString()} Hz` : 'Connect Audio In'}</span>
      {phase === 'recording' ? <button className="can-node-error" onClick={() => Bridge.wavRecorder(id, 'stop')}>Stop recording</button>
        : <button className="can-node-action" disabled={disabled || phase === 'finishing' || !status?.inputChannels}
          onClick={() => Bridge.wavRecorder(id, 'record')}>{phase === 'finishing' ? 'Saving…' : 'Record WAV…'}</button>}
    </div>
    <p className="can-node-muted">32-bit float WAV</p>
    {phase !== 'idle' && <div className="can-node-recording" role="status" data-wav-phase={phase}>
      <span>{phase === 'recording' ? 'Recording' : phase === 'saved' ? 'Saved' : phase === 'finishing' ? 'Finalizing' : 'Interrupted'}
        {wav?.frames ? ` · ${wav.frames.toLocaleString()} frames` : ''}{wav && wav.segments > 1 ? ` · ${wav.segments} files` : ''}</span>
      {wav?.path && <span className="can-node-muted" title={wav.path}>{wav.path}</span>}
    </div>}
    {wav?.error && <p role="alert" className="can-node-error">{wav.error}</p>}
  </>;
}

export default memo(function CanGraphNode({ id, data, selected }: NodeProps) {
  const type = Number(data.nodeType);
  const accent = type === GRAPH_WAV_RECORDER ? 'var(--audio)' : type === GRAPH_CAN_INPUT ? 'var(--can-frames)' : 'var(--can)';
  const [settings, setSettings] = useState(() => readSettings(data.settingsJson as string));
  const [status, setStatus] = useState<AudioModuleStatus>();
  const body = useRef<HTMLDivElement>(null);
  const { collapsed, toggleCollapsed } = useNodeCollapsed(id, data._forceCollapsed as boolean | undefined);
  const { handleDelete } = useNodeDelete(id);
  useEffect(() => setSettings(readSettings(data.settingsJson as string)), [data.settingsJson]);
  useEffect(() => Bridge.onPortActivity(entries => {
    const next = entries.find(entry => entry.id === id)?.audioModule;
    if (next) setStatus(next);
  }), [id]);
  const ports = (data.ports ?? []) as RawPort[];
  const inputs = ports.filter(port => port.direction === 'input'), outputs = ports.filter(port => port.direction === 'output');
  const patch = (values: Settings) => {
    const next = { ...settings, ...values };
    setSettings(next);
    Bridge.commitSettingsChange(id, next);
  };
  return <div className="can-graph-node" data-can-module={type} style={{ borderColor: selected ? accent : undefined, borderTopColor: accent }}>
    {[inputs, outputs].flatMap(side => side.map((port, index) => <NodeHandle key={port.id} nodeId={id} portId={port.id}
      label={displayLabel(type, port)} direction={port.direction === 'input' ? 'in' : 'out'} colour={portColor(port)}
      index={index} total={side.length} portBodyRef={body} anchor={`can-port-${index}`} />))}
    <NodeHeader title={String(data.customName || titles[type])} accent={accent} collapsed={collapsed} onToggleCollapsed={toggleCollapsed}
      rename={{ value: String(data.customName || ''), placeholder: titles[type], onCommit: name => Bridge.setNodeLabel(id, name) }}
      onDelete={handleDelete} />
    {!collapsed && <div className="can-node-body nodrag nowheel" ref={body} onPointerDown={e => e.stopPropagation()}>
      <div className="can-node-ports">
        {Array.from({ length: Math.max(inputs.length, outputs.length) }, (_, index) =>
          <div className="can-node-row" key={index} data-port-anchor={`can-port-${index}`}>
            {[inputs[index], outputs[index]].map((port, side) =>
              <span key={side} style={{ color: port && portColor(port) }}>{port && displayLabel(type, port)}</span>)}
          </div>)}
      </div>
      {type === GRAPH_CAN_INPUT && <CanInputPanel settings={settings} patch={patch} />}
      {type === GRAPH_DBC_DECODER && <DecoderPanel settings={settings} status={status} patch={patch} />}
      {type === GRAPH_CAN_DISPLAY && <CanDisplayPanel status={status} />}
      {type === GRAPH_CAN_RESAMPLER && <ResamplerPanel settings={settings} status={status} patch={patch} />}
      {type === GRAPH_WAV_RECORDER && <RecorderPanel id={id} status={status} disabled={!!data.disabled} />}
    </div>}
  </div>;
});
