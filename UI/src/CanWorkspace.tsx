import { memo, useEffect, useMemo, useRef, useState } from 'react';
import { Bridge, type CanChannelSettings, type CanFrameRow, type CanPoint, type CanSignal, type CanState, type GraphState } from './Bridge';
import { themeColor, useTheme } from './Theme';
import './CanWorkspace.css';

const arbitrationRates = [40000, 50000, 100000, 125000, 250000, 500000, 800000, 1000000];
const dataRates = [100000, 125000, 250000, 500000, 800000, 1000000, 2000000, 4000000, 5000000];
const spans = [5, 10, 30, 60];
const historyLimit = 8192;
const logLimit = 500;
const palette = ['--can', '--audio', '--wave-trigger', '--accent', '--dmx'];
const seconds = (usec: number) => (usec / 1e6).toFixed(3);
const numeric = (value: number) => String(Number(value.toPrecision(7)));
const rateLabel = (rate: number) => rate >= 1000000 ? `${rate / 1000000} Mbit/s` : `${rate / 1000} kbit/s`;
const fileName = (path: string) => path.slice(Math.max(path.lastIndexOf('/'), path.lastIndexOf('\\')) + 1);
const labelSignal = (signal: CanSignal) => `CAN${signal.channel} · ${signal.message}.${signal.name}`;

export const CanPlot = memo(function CanPlot({ signal, points, nowUs, span, colour }: {
  signal: CanSignal; points: CanPoint[]; nowUs: number; span: number; colour: string;
}) {
  const canvas = useRef<HTMLCanvasElement>(null);
  const theme = useTheme();

  useEffect(() => {
    const element = canvas.current;
    if (!element) return;
    const draw = () => {
      const width = element.clientWidth, height = element.clientHeight;
      const pixelRatio = window.devicePixelRatio || 1;
      if (width === 0 || height === 0) return;
      element.width = Math.round(width * pixelRatio);
      element.height = Math.round(height * pixelRatio);
      const ctx = element.getContext('2d');
      if (!ctx) return;
      ctx.scale(pixelRatio, pixelRatio);
      ctx.fillStyle = themeColor('--scope-bg');
      ctx.fillRect(0, 0, width, height);
      const left = 57, right = width - 12, top = 9, bottom = height - 24;
      if (right <= left) return;
      const end = Math.max(span * 1e6, nowUs);
      const start = end - span * 1e6;
      const visible = points.filter(point => point[1] >= start && point[1] <= end);
      let lower = visible.length ? visible[0][2] : 0, upper = visible.length ? lower : 1;
      for (const point of visible) {
        lower = Math.min(lower, point[2]);
        upper = Math.max(upper, point[2]);
      }
      const pad = lower === upper ? Math.max(Math.abs(lower) * 0.05, 1e-3) : (upper - lower) * 0.08;
      lower -= pad;
      upper += pad;
      ctx.font = '10px monospace';
      ctx.fillStyle = themeColor('--plot-label');
      ctx.strokeStyle = themeColor('--plot-grid');
      ctx.lineWidth = 1;
      ctx.beginPath();
      for (let i = 0; i <= 4; ++i) {
        const x = left + (right - left) * i / 4;
        ctx.moveTo(x, top); ctx.lineTo(x, bottom);
        const tick = (start + (end - start) * i / 4) / 1e6;
        ctx.textAlign = i === 4 ? 'right' : i === 0 ? 'left' : 'center';
        ctx.fillText(`${Number(tick.toFixed(2))} s`, x, bottom + 15);
        const y = top + (bottom - top) * i / 4;
        ctx.moveTo(left, y); ctx.lineTo(right, y);
        ctx.textAlign = 'right';
        ctx.fillText(String(Number((upper - (upper - lower) * i / 4).toPrecision(4))), left - 5, y + 4);
      }
      ctx.stroke();
      if (!visible.length) {
        ctx.textAlign = 'left';
        ctx.fillText('Waiting for samples', left + 10, top + 20);
        return;
      }
      ctx.strokeStyle = themeColor(colour);
      ctx.lineWidth = 1.4;
      ctx.beginPath();
      let previous: CanPoint | undefined;
      const plotted: { x: number; low: number; high: number; point: CanPoint }[] = [];
      // Keep the extrema in each horizontal pixel when frames are denser than the display.
      for (const point of visible) {
        const x = Math.floor(left + (point[1] - start) * (right - left) / (end - start));
        const y = bottom - (point[2] - lower) * (bottom - top) / (upper - lower);
        const last = plotted[plotted.length - 1];
        if (last?.x === x && last.point[3] === point[3]) {
          last.low = Math.min(last.low, y);
          last.high = Math.max(last.high, y);
        } else {
          plotted.push({ x, low: y, high: y, point });
        }
      }
      for (const item of plotted) {
        if (!previous || previous[3] !== item.point[3]) ctx.moveTo(item.x, item.low);
        else ctx.lineTo(item.x, item.low);
        ctx.lineTo(item.x, item.high);
        previous = item.point;
      }
      ctx.stroke();
      if (plotted.length === 1 && plotted[0].low === plotted[0].high) {
        ctx.fillStyle = themeColor(colour);
        ctx.fillRect(plotted[0].x - 2, plotted[0].low - 2, 4, 4);
      }
    };
    draw();
    const observer = new ResizeObserver(draw);
    observer.observe(element);
    return () => observer.disconnect();
  }, [points, nowUs, span, theme, colour]);

  const latest = points[points.length - 1];
  return <section className="can-chart" data-can-chart={signal.key}>
    <header><span title={labelSignal(signal)}>{labelSignal(signal)}</span>
      <strong>{latest ? numeric(latest[2]) : '—'} {signal.unit}</strong></header>
    <canvas ref={canvas} aria-label={`${labelSignal(signal)} over time (${signal.unit || 'unitless'})`} />
  </section>;
});

export default function CanWorkspace({ active, graph }: { active: boolean; graph: GraphState | null }) {
  const [state, setState] = useState<CanState>();
  const [catalog, setCatalog] = useState<CanSignal[]>([]);
  const [checked, setChecked] = useState<string[]>([]);
  const [log, setLog] = useState<CanFrameRow[]>([]);
  const [, refreshSamples] = useState(0);
  const latest = useRef(new Map<string, CanPoint>());
  const histories = useRef(new Map<string, CanPoint[]>());
  const revisions = useRef<{ connection: number; dbc: number } | undefined>(undefined);
  const [view, setView] = useState<'signals' | 'frames'>('signals');
  const [span, setSpan] = useState(10);
  const [filter, setFilter] = useState('');
  const [channelFilter, setChannelFilter] = useState('all');
  const [onlyChecked, setOnlyChecked] = useState(false);
  const [joint, setJoint] = useState(false);
  const [target, setTarget] = useState('');
  const [audioChannels, setAudioChannels] = useState('');
  const [delay, setDelay] = useState('');
  const [rpm, setRpm] = useState('');

  useEffect(() => Bridge.onCanState(next => {
    const previous = revisions.current;
    const connected = previous && previous.connection !== next.connectionRevision;
    if (connected || (previous && previous.dbc !== next.dbcRevision)) {
      latest.current.clear();
      histories.current.clear();
      if (connected) setLog([]);
    }
    revisions.current = { connection: next.connectionRevision, dbc: next.dbcRevision };
    setState(next);
  }), []);
  useEffect(() => Bridge.onCanCatalog(items => {
    setCatalog(items);
    const keys = new Set(items.map(item => item.key));
    for (const key of latest.current.keys()) if (!keys.has(key)) latest.current.delete(key);
    for (const key of histories.current.keys()) if (!keys.has(key)) histories.current.delete(key);
  }), []);
  const watchedSignature = JSON.stringify(state?.watched ?? []);
  useEffect(() => { setChecked(JSON.parse(watchedSignature) as string[]); }, [watchedSignature]);
  const link = state?.link;
  useEffect(() => {
    Bridge.canAction('visible', { visible: active });
    return () => { if (active) Bridge.canAction('visible', { visible: false }); };
  }, [active]);
  useEffect(() => Bridge.onCanBatch(batch => {
    for (const point of batch.latest ?? batch.values) latest.current.set(point[0], point);
    const changed = new Map<string, CanPoint[]>();
    for (const point of batch.values) {
      const key = point[0];
      let series = changed.get(key);
      if (!series) {
        series = [...(histories.current.get(key) ?? [])];
        changed.set(key, series);
      }
      series.push(point);
    }
    for (const [key, series] of changed) {
      series.sort((a, b) => a[1] - b[1]);
      const cutoff = series[series.length - 1][1] - 60e6;
      const first = series.findIndex(point => point[1] >= cutoff);
      histories.current.set(key, series.slice(Math.max(first, series.length - historyLimit)));
    }
    if (batch.frames.length) setLog(previous => [...previous, ...batch.frames].slice(-logLimit));
    if (changed.size || batch.latest?.length) refreshSamples(previous => previous + 1);
  }), []);

  const checkedSet = useMemo(() => new Set(checked), [checked]);
  const selected = useMemo(() => catalog.filter(signal => checkedSet.has(signal.key)), [catalog, checkedSet]);
  const query = filter.trim().toLowerCase();
  const visibleSignals = useMemo(() => catalog.filter(signal =>
    (channelFilter === 'all' || String(signal.channel) === channelFilter) && (!onlyChecked || checkedSet.has(signal.key)) &&
    (!query || labelSignal(signal).toLowerCase().includes(query) || signal.id.toLowerCase().includes(query))
  ), [catalog, channelFilter, onlyChecked, checkedSet, query]);
  const targets = useMemo(() => graph?.nodes.flatMap(node => node.ports
    .filter(port => port.type === 'audio' && port.direction === 'output')
    .map(port => ({ key: `${node.id}/${port.id}`, port: port.id, node: node.id,
      label: `${node.customName || node.label} · ${port.label}` }))) ?? [], [graph]);
  const audio = targets.find(item => item.key === target);
  const lastPhase = state?.recording.phase ?? 'idle';
  const busy = lastPhase === 'recording' || lastPhase === 'finishing';
  const locked = link !== 'idle' || busy;
  const listening = link === 'listening';
  const selectedRpm = selected.find(signal => signal.key === rpm && state?.channels[signal.channel]?.enabled);
  const requestedChannels = audioChannels.trim() ? audioChannels.trim().split(/[\s,]+/).map(text => Number(text) - 1) : [];
  const validChannels = requestedChannels.every(channel => Number.isInteger(channel) && channel >= 0 && channel < 64);
  const delaySamples = delay === '' ? null : Number(delay);
  const validDelay = delaySamples === null || (Number.isInteger(delaySamples) && delaySamples >= 0 && delaySamples <= 10000000);
  const enabledCount = selected.filter(signal => state?.channels[signal.channel]?.enabled).length;
  const canRecord = listening && !busy && enabledCount > 0 && (!joint || (!!audio && !!selectedRpm && validChannels && validDelay));
  const updateChannel = (channel: number, settings: Partial<CanChannelSettings>) =>
    Bridge.canAction('configure', { channel, ...settings });
  const toggleSignal = (key: string) => {
    const next = checkedSet.has(key) ? checked.filter(item => item !== key) : [...checked, key];
    setChecked(next);
    Bridge.canAction('watch', { keys: next });
  };
  const plotTime = state?.elapsedUs ?? 0;
  const visibleFrames = log.filter(frame => (channelFilter === 'all' || String(frame[2]) === channelFilter) &&
    (!query || frame[3].toLowerCase().includes(query))).slice(-120).reverse();

  if (!state) return <main className="can-workspace"><p>Waiting for the CAN workspace…</p></main>;

  return <main className="can-workspace" aria-label="CAN workspace">
    <aside className="can-config">
      <section className="can-panel">
        <h2>Device</h2>
        <div className="can-device-label">ZLG USBCANFD-200U</div>
        <div className="can-path" title={state.sdk}>{state.sdk}</div>
        <button disabled={locked} onClick={() => Bridge.canAction('chooseSdk')}>Locate ZCANPRO</button>
        <label className="can-field">Device index
          <input type="number" min="0" max="31" value={state.index} disabled={locked}
            onChange={e => Bridge.canAction('configure', { index: Number(e.target.value) })} />
        </label>
        <button className="can-primary" disabled={link === 'closing' || (link === 'idle' && !state.channels.some(channel => channel.enabled))}
          onClick={() => Bridge.canAction(link === 'idle' ? 'connect' : 'disconnect')}>
          {link === 'idle' ? 'Connect' : link === 'closing' ? 'Disconnecting…' : 'Disconnect'}
        </button>
      </section>
      <section className="can-panel">
        <h2>Port Types</h2>
        {state.channels.map((channel, index) => <fieldset className="can-port" key={index}>
          <legend>CAN{index}</legend>
          <label className="can-check"><input type="checkbox" checked={channel.enabled} disabled={locked}
            onChange={e => updateChannel(index, { enabled: e.target.checked })} />Enable this channel</label>
          <label className="can-field">Protocol
            <select value={channel.mode} disabled={locked}
              onChange={e => updateChannel(index, { mode: e.target.value as CanChannelSettings['mode'] })}>
              <option value="classic">Classical CAN</option><option value="fd">CAN FD (ISO)</option>
              <option value="fd-non-iso">CAN FD (non-ISO)</option>
            </select>
          </label>
          <div className="can-rate-fields">
            <label className="can-field">Nominal rate
              <select value={channel.arbitration} disabled={locked} onChange={e => updateChannel(index, { arbitration: Number(e.target.value) })}>
                {arbitrationRates.map(rate => <option key={rate} value={rate}>{rateLabel(rate)}</option>)}
              </select>
            </label>
            <label className="can-field">Data rate
              <select value={channel.data} disabled={locked || channel.mode === 'classic'} onChange={e => updateChannel(index, { data: Number(e.target.value) })}>
                {dataRates.map(rate => <option key={rate} value={rate}>{rateLabel(rate)}</option>)}
              </select>
            </label>
          </div>
          <div className="can-file">
            <button disabled={busy} onClick={() => Bridge.canAction('chooseDbc', { channel: index })}>Load DBC</button>
            {channel.dbc && <button disabled={busy} onClick={() => Bridge.canAction('clearDbc', { channel: index })}>Clear</button>}
          </div>
          {channel.dbc && <div className="can-path" title={channel.dbc}>{fileName(channel.dbc)}</div>}
          {channel.dbcError && <div className="can-error" role="alert">{channel.dbcError}</div>}
          {listening && channel.enabled && <div className="can-path">{channel.frames.toLocaleString()} frames · {channel.matched.toLocaleString()} matched</div>}
          {channel.busCode !== 0 && <div className="can-error">Bus status 0x{channel.busCode.toString(16).toUpperCase()}</div>}
        </fieldset>)}
      </section>
    </aside>

    <div className="can-content">
      <header className="can-heading">
        <h1>CAN Monitor</h1>
        <span className={listening ? 'can-live' : undefined}>{({ idle: 'Disconnected', opening: 'Connecting…', listening: 'Listening', closing: 'Disconnecting…' })[state.link]}</span>
      </header>
      {state.message && <div className="can-status" role="status">{state.message}</div>}

      <section className="can-panel can-record" aria-label="CAN recording">
        <div className="can-record-top">
          <h2>Recording</h2>
          <div className="can-record-tabs" aria-label="Recording mode">
            <button aria-pressed={!joint} disabled={busy} onClick={() => setJoint(false)}>CAN only</button>
            <button aria-pressed={joint} disabled={busy} onClick={() => setJoint(true)}>CAN + Audio</button>
          </div>
          <div className="can-record-buttons">
            <span>{enabledCount} selected</span>
            {lastPhase === 'recording' ? <button className="can-stop" onClick={() => Bridge.canAction('stop')}>Stop recording</button>
              : <button className="can-primary" disabled={!canRecord} onClick={() => Bridge.canAction('record',
                { keys: checked, joint, rpm, node: audio?.node, port: audio?.port, audioChannels: requestedChannels, delay: delaySamples })}>
                {lastPhase === 'finishing' ? 'Saving…' : 'Start recording'}
              </button>}
          </div>
        </div>
        {joint && <div className="can-joint-fields">
          <label className="can-field">Algorithm output
            <select value={target} disabled={busy} onChange={e => setTarget(e.target.value)}>
              <option value="">Select an audio output</option>
              {targets.map(item => <option key={item.key} value={item.key}>{item.label}</option>)}
            </select>
          </label>
          <label className="can-field">RPM reference
            <select value={rpm} disabled={busy} onChange={e => setRpm(e.target.value)}>
              <option value="">Select a checked signal</option>
              {selected.map(signal => <option key={signal.key} value={signal.key}>{labelSignal(signal)} {signal.unit}</option>)}
            </select>
          </label>
          <label className="can-field">Audio channels
            <input value={audioChannels} disabled={busy} placeholder="All (or 1, 2…)" aria-invalid={!validChannels}
              onChange={e => setAudioChannels(e.target.value)} />
          </label>
          <label className="can-field">Known delay (samples)
            <input type="number" min="0" value={delay} disabled={busy} placeholder="Unknown"
              aria-invalid={!validDelay} onChange={e => setDelay(e.target.value)} />
          </label>
        </div>}
        {lastPhase !== 'idle' && <div className="can-record-status" data-recording-phase={lastPhase}>
          <span>{lastPhase === 'recording' ? 'Recording' : lastPhase === 'finishing' ? 'Finalizing' : lastPhase === 'saved' ? 'Saved' : 'Interrupted'}</span>
          <span>{state.recording.signalRows.toLocaleString()} signal rows</span>
          {state.recording.audioFrames > 0 && <span>{state.recording.audioFrames.toLocaleString()} audio frames</span>}
          {state.recording.folder && <span className="can-path" title={state.recording.folder}>{state.recording.folder}</span>}
        </div>}
        {state.recording.error && <div className="can-error" role="alert">{state.recording.error}</div>}
      </section>

      <section className="can-panel">
        <div className="can-search">
          <div className="can-record-tabs" aria-label="CAN monitor view">
            <button aria-pressed={view === 'signals'} onClick={() => setView('signals')}>Signals</button>
            <button aria-pressed={view === 'frames'} onClick={() => setView('frames')}>Raw frames</button>
          </div>
          <input aria-label="Filter CAN data" value={filter} placeholder={view === 'signals' ? 'Find a signal, message or ID' : 'Filter by CAN ID'}
            onChange={e => setFilter(e.target.value)} />
          <select aria-label="Filter CAN channel" value={channelFilter} onChange={e => setChannelFilter(e.target.value)}>
            <option value="all">Both channels</option><option value="0">CAN0</option><option value="1">CAN1</option>
          </select>
          {view === 'signals' && <label className="can-check"><input type="checkbox" checked={onlyChecked}
            onChange={e => setOnlyChecked(e.target.checked)} />Selected</label>}
        </div>
        {view === 'signals' ? <div className="can-table-wrap">
          <table className="can-table">
            <thead><tr><th>Plot / record</th><th>Channel</th><th>Message</th><th>Signal</th><th>Value</th><th>Unit</th><th>Updated (s)</th></tr></thead>
            <tbody>
              {visibleSignals.slice(0, 200).map(signal => {
                const sample = latest.current.get(signal.key);
                return <tr key={signal.key} data-can-signal={signal.key}>
                  <td><input aria-label={`Select ${labelSignal(signal)}`} type="checkbox" checked={checkedSet.has(signal.key)}
                    onChange={() => toggleSignal(signal.key)} /></td>
                  <td>CAN{signal.channel}</td><td title={signal.id}>{signal.message}</td><td>{signal.name}</td>
                  <td>{sample ? numeric(sample[2]) : '—'}</td><td>{signal.unit || '—'}</td><td>{sample ? seconds(sample[1]) : '—'}</td>
                </tr>;
              })}
            </tbody>
          </table>
          {!visibleSignals.length && <p className="can-empty">{catalog.length ? 'No matching signals.' : 'Load a DBC file to see decoded signals.'}</p>}
          {visibleSignals.length > 200 && <p className="can-empty">Showing 200 of {visibleSignals.length} signals. Refine the filter.</p>}
        </div> : <div className="can-table-wrap">
          <table className="can-table can-raw">
            <thead><tr><th>Time (s)</th><th>Channel</th><th>ID</th><th>Type</th><th>DLC</th><th>Bytes</th><th>Payload</th><th>DBC</th></tr></thead>
            <tbody>{visibleFrames.map(frame => <tr key={frame[0]}>
              <td>{seconds(frame[1])}</td><td>CAN{frame[2]}</td><td>{frame[3]}</td><td>{frame[4]}</td>
              <td>{frame[5]}</td><td>{frame[6]}</td><td>{frame[7].replace(/(..)(?!$)/g, '$1 ')}</td><td>{frame[8] ? 'Matched' : '—'}</td>
            </tr>)}</tbody>
          </table>
          {!visibleFrames.length && <p className="can-empty">No matching frames received.</p>}
        </div>}
      </section>

      {view === 'signals' && <section className="can-panel">
        <header className="can-trends-heading"><h2>Live curves</h2><label>Time span
          <select value={span} onChange={e => setSpan(Number(e.target.value))}>
            {spans.map(length => <option key={length} value={length}>{length} s</option>)}
          </select>
        </label></header>
        <div className="can-plots">
          {selected.map((signal, index) => <CanPlot key={signal.key} signal={signal} points={histories.current.get(signal.key) ?? []}
            nowUs={plotTime} span={span} colour={palette[index % palette.length]} />)}
        </div>
        {!selected.length && <p className="can-empty">Select DBC signals to plot their values.</p>}
      </section>}
    </div>
  </main>;
}
