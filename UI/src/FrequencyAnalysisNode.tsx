import { memo, useCallback, useEffect, useMemo, useRef, useState } from 'react';
import type { CSSProperties, ReactNode } from 'react';
import { NodeProps } from '@xyflow/react';
import { Bridge } from './Bridge';
import { Checkbox, NodeHandle, NodeHeader, SettingsPanelHeader, useNodeCollapsed, useNodeDelete, useNodeSettings } from './NodeUtils';
import { NodeSelect } from './NodeSelect';
import ValueBox from './ValueBox';
import { themeColor, useTheme } from './Theme';
import { FFT_SIZES, WINDOWS, WEIGHTINGS, FREQUENCY_DEFAULTS, FrequencyAnalysisSettings, FrequencyWeighting, SpectrumTrace,
  frequencyRange, readFrequencySettings, visibleFrequencyChannels } from './FrequencyAnalysisSettings';
import { weightingOffsets } from './FrequencyWeighting';

const WIDTH = 500, HEIGHT = 240;
const plotBounds = (width: number) => ({ left: 48, right: width - 14, top: 22, bottom: HEIGHT - 28 });
const GRID_GAP = 8, GRID_PLOT_WIDTH = 360;
const hz = (v: number) => v >= 1000 ? `${Number((v / 1000).toFixed(2))}k` : `${Number(v.toFixed(1))}`;
const windowLabel = (name: string) => WINDOWS.find(w => w.id === name)?.name ?? name;
const weightingLabel = (id: FrequencyWeighting) => WEIGHTINGS.find(w => w.id === id)?.name ?? WEIGHTINGS[0].name;
const spectrumGrid = ({ sr, fftSize }: Pick<SpectrumTrace, 'sr' | 'fftSize'>) => `${sr}/${fftSize}`;
const button: CSSProperties = { fontSize: 10, border: '1px solid var(--border)', borderRadius: 3,
  padding: '4px 8px', background: 'var(--surface2)', color: 'var(--text-dim)', cursor: 'pointer' };

function draw(ctx: CanvasRenderingContext2D, s: FrequencyAnalysisSettings, live: SpectrumTrace | null,
  sampleRate: number, channels: number, cursor: number | null, canvasWidth: number, offsetsByGrid: ReadonlyMap<string, Float64Array>) {
  const PLOT = plotBounds(canvasWidth);
  const range = frequencyRange(s, sampleRate);
  const width = PLOT.right - PLOT.left, height = PLOT.bottom - PLOT.top;
  const xAt = (f: number) => PLOT.left + width * (s.scale === 'log'
    ? Math.log(f / range.minimum) / Math.log(range.maximum / range.minimum)
    : (f - range.minimum) / (range.maximum - range.minimum));
  const yAt = (db: number) => PLOT.bottom - height * (db - s.dbMin) / (s.dbMax - s.dbMin);
  ctx.clearRect(0, 0, canvasWidth, HEIGHT);
  ctx.fillStyle = themeColor('--scope-bg'); ctx.fillRect(0, 0, canvasWidth, HEIGHT);
  ctx.font = '10px monospace'; ctx.lineWidth = 0.5;
  ctx.fillStyle = themeColor('--plot-label'); ctx.fillText(`PSD · dBFS/Hz · ${weightingLabel(s.weighting)}`, 5, 12);
  ctx.fillText('Hz', canvasWidth - 22, HEIGHT - 3);
  ctx.strokeStyle = themeColor('--plot-grid'); ctx.beginPath();
  for (let i = 0; i <= 5; ++i) {
    const db = s.dbMin + (s.dbMax - s.dbMin) * i / 5;
    const y = yAt(db); ctx.moveTo(PLOT.left, y); ctx.lineTo(PLOT.right, y);
    ctx.fillText(db.toFixed(0), 4, y + 3);
  }
  const ticks: number[] = [];
  if (s.scale === 'linear') for (let i = 0; i <= 5; ++i) ticks.push(range.minimum + (range.maximum - range.minimum) * i / 5);
  else {
    ticks.push(range.minimum);
    for (let decade = 1; decade <= range.maximum; decade *= 10)
      for (const multiple of [1, 2, 5]) if (decade * multiple > range.minimum && decade * multiple < range.maximum) ticks.push(decade * multiple);
    ticks.push(range.maximum);
  }
  let lastLabelX = -100;
  for (const f of ticks) {
    const x = xAt(f); ctx.moveTo(x, PLOT.top); ctx.lineTo(x, PLOT.bottom);
    if (x - lastLabelX > 37 && (range.maximum === f || x < PLOT.right - 35)) {
      ctx.fillText(hz(f), Math.min(PLOT.right - 15, x - 10), HEIGHT - 12); lastLabelX = x;
    }
  }
  ctx.stroke();
  ctx.save(); ctx.beginPath(); ctx.rect(PLOT.left, PLOT.top, width, height); ctx.clip();
  const trace = (spectrum: SpectrumTrace | null, colour: string, held: boolean) => {
    if (!spectrum?.decibels.length) return;
    const binHz = spectrum.sr / spectrum.fftSize;
    const offsets = offsetsByGrid.get(spectrumGrid(spectrum));
    ctx.strokeStyle = colour; ctx.lineWidth = held ? 1.3 : 1.5; ctx.setLineDash(held ? [5, 3] : []);
    ctx.beginPath(); let started = false;
    const first = Math.max(s.scale === 'log' || offsets ? 1 : 0, Math.floor(range.minimum / binHz));
    const last = Math.min(spectrum.decibels.length - 1, Math.ceil(range.maximum / binHz));
    for (let bin = first; bin <= last; ++bin) {
      const x = xAt(bin * binHz), y = yAt(spectrum.decibels[bin] + (offsets?.[bin] ?? 0));
      if (!started) { ctx.moveTo(x, y); started = true; } else ctx.lineTo(x, y);
    }
    ctx.stroke(); ctx.setLineDash([]);
  };
  trace(s.held, themeColor('--wave-trigger'), true);
  trace(live, themeColor('--audio'), false);
  if (cursor !== null) {
    const x = xAt(cursor); ctx.strokeStyle = themeColor('--text-dim'); ctx.setLineDash([2, 3]);
    ctx.beginPath(); ctx.moveTo(x, PLOT.top); ctx.lineTo(x, PLOT.bottom); ctx.stroke(); ctx.setLineDash([]);
  }
  ctx.restore();
  if (!live?.decibels.length) {
    ctx.fillStyle = themeColor('--text-muted');
    ctx.fillText(channels === 0 ? 'Connect an audio signal' : s.channel >= channels ? 'Selected channel is unavailable' : 'Collecting samples for FFT…', PLOT.left + 12, PLOT.top + 20);
  }
}

const SpectrumPlot = memo(function SpectrumPlot({ settings, channel, live, held, sampleRate, inputChannels, canvasWidth, offsetsByGrid, onHold, onClear }: {
  settings: FrequencyAnalysisSettings; channel: number; live: SpectrumTrace | null; held: SpectrumTrace | null;
  sampleRate: number; inputChannels: number; canvasWidth: number; offsetsByGrid: ReadonlyMap<string, Float64Array>;
  onHold: (channel: number) => void; onClear: (channel: number) => void;
}) {
  const canvas = useRef<HTMLCanvasElement>(null);
  const [cursor, setCursor] = useState<number | null>(null);
  const theme = useTheme();
  const range = frequencyRange(settings, sampleRate);
  const plot = plotBounds(canvasWidth);
  useEffect(() => {
    const raf = requestAnimationFrame(() => {
      const ctx = canvas.current?.getContext('2d');
      if (ctx) draw(ctx, { ...settings, channel, held }, live, sampleRate, inputChannels, cursor, canvasWidth, offsetsByGrid);
    });
    return () => cancelAnimationFrame(raf);
  }, [settings, channel, live, held, sampleRate, inputChannels, cursor, canvasWidth, offsetsByGrid, theme]);
  const atCursor = (trace: SpectrumTrace | null) => {
    if (!trace || cursor === null || cursor > trace.sr / 2) return '—';
    const bin = Math.round(cursor * trace.fftSize / trace.sr);
    const value = trace.decibels[bin];
    if (value === undefined) return '—';
    const db = value + (offsetsByGrid.get(spectrumGrid(trace))?.[bin] ?? 0);
    return `${db === -Infinity ? '−∞' : db.toFixed(1)} dBFS/Hz`;
  };
  return <section data-spectrum-channel={channel} style={{ minWidth: 0, border: '1px solid var(--border)', borderRadius: 4 }}>
    <div style={{ padding: '5px 7px', fontSize: 10, color: 'var(--audio)', background: 'var(--surface2)' }}>Ch {channel + 1}</div>
    <canvas ref={canvas} width={canvasWidth} height={HEIGHT}
      aria-label={settings.layout === 'single' ? 'Welch power spectral density' : `Welch power spectral density — Ch ${channel + 1}`}
      aria-description={`${weightingLabel(settings.weighting)} weighting, dBFS per hertz`}
      onMouseMove={event => {
        const bounds = event.currentTarget.getBoundingClientRect();
        const position = Math.max(0, Math.min(1, ((event.clientX - bounds.left) * canvasWidth / bounds.width - plot.left) / (plot.right - plot.left)));
        setCursor(settings.scale === 'log' ? range.minimum * Math.pow(range.maximum / range.minimum, position) : range.minimum + (range.maximum - range.minimum) * position);
      }} onMouseLeave={() => setCursor(null)} style={{ display: 'block', width: '100%', borderRadius: 3, cursor: 'crosshair' }} />
    <div style={{ display: 'flex', gap: 10, alignItems: 'center', margin: '7px 5px 0', fontSize: 10 }}>
      <span style={{ color: 'var(--audio)' }}>━ Live</span>
      <span style={{ color: 'var(--wave-trigger)' }}>┄ Held{held ? ` · Ch ${held.channel + 1}` : ''}</span>
      <button style={{ ...button, marginLeft: 'auto', opacity: live?.decibels.length ? 1 : 0.45 }} disabled={!live?.decibels.length}
        onClick={() => onHold(channel)} title="Capture this channel's Welch spectrum; live analysis continues">{held ? 'Replace held' : 'Hold spectrum'}</button>
      <button style={button} disabled={!held} onClick={() => onClear(channel)}>Clear held</button>
    </div>
    <div style={{ minHeight: 16, fontSize: 9, color: 'var(--text-muted)', margin: '5px' }}>
      {cursor === null ? `${sampleRate} Hz · Δf ${(sampleRate / settings.fftSize).toFixed(2)} Hz · ${live?.averages ?? 0}/${settings.averages} segments · 50% overlap`
        : `${cursor.toFixed(1)} Hz · Live ${atCursor(live)} · Held ${atCursor(held)}`}
    </div>
    {held && <div style={{ fontSize: 9, color: 'var(--text-muted)', margin: 5 }} title={held.capturedAt}>
      Held: Ch {held.channel + 1} · {held.fftSize} points · {windowLabel(held.window)} · {held.sr} Hz · {held.averages} segments
    </div>}
  </section>;
});

function FrequencyAnalysisNode({ id, data, selected }: NodeProps) {
  const [settings, setSettings] = useState(() => readFrequencySettings(data.settingsJson as string | undefined));
  const [{ sampleRate, inputChannels, traces }, setCapture] = useState({ sampleRate: 48000, inputChannels: 0, traces: {} as Record<number, SpectrumTrace> });
  const settingsRef = useRef(settings); settingsRef.current = settings;
  const body = useRef<HTMLDivElement>(null);
  const { showSettings, toggleSettings, closeSettings } = useNodeSettings(id);
  const { collapsed, toggleCollapsed } = useNodeCollapsed(id, data._forceCollapsed as boolean | undefined);
  const { handleDelete } = useNodeDelete(id);
  useEffect(() => { setSettings(readFrequencySettings(data.settingsJson as string | undefined)); }, [data.settingsJson]);
  const patch = useCallback((values: Partial<FrequencyAnalysisSettings>) => {
    const next = { ...settingsRef.current, ...values };
    settingsRef.current = next; setSettings(next); Bridge.commitSettingsChange(id, next);
    if ('customName' in values) Bridge.setNodeLabel(id, values.customName ?? '');
  }, [id]);
  const channelSelection = JSON.stringify(settings.selectedChannels);
  useEffect(() => { setCapture(old => ({ ...old, traces: {} })); },
    [settings.fftSize, settings.window, settings.channel, settings.averages, settings.layout, channelSelection]);
  useEffect(() => Bridge.onWelchSnapshot(snapshots => {
    const s = settingsRef.current;
    const matches = snapshots.filter(snap => snap.nodeId === id && snap.fftSize === s.fftSize && snap.window === s.window
      && snap.requestedAverages === s.averages && (snap.layout ?? 'single') === s.layout
      && (s.layout === 'stacked' || snap.channel === s.channel));
    const latest = matches[matches.length - 1];
    if (!latest) return;
    setCapture(old => {
      const next = old.sampleRate === latest.sr && old.inputChannels === latest.inputChannels ? { ...old.traces } : {} as Record<number, SpectrumTrace>;
      for (const snap of matches) {
        if (snap.channel < 0 || snap.channel >= latest.inputChannels || snap.sr !== latest.sr || snap.inputChannels !== latest.inputChannels) continue;
        if (s.layout === 'stacked' && s.selectedChannels !== null && !s.selectedChannels.includes(snap.channel)) continue;
        next[snap.channel] = { ...snap, decibels: snap.decibels ? snap.decibels.split(',').map(Number) : [], capturedAt: new Date().toISOString() };
      }
      return { sampleRate: latest.sr, inputChannels: latest.inputChannels, traces: next };
    });
  }), [id]);
  const { fftSize, weighting, held, heldChannels } = settings;
  const offsetsByGrid = useMemo(() => {
    const offsets = new Map<string, Float64Array>();
    if (weighting === 'z') return offsets;
    // Live channels share a grid. Held references keep their captured grids.
    const grids = [{ sr: sampleRate, fftSize }, ...heldChannels];
    if (held) grids.push(held);
    for (const grid of grids) {
      const key = spectrumGrid(grid);
      if (!offsets.has(key)) offsets.set(key, weightingOffsets(weighting, grid.sr, grid.fftSize));
    }
    return offsets;
  }, [fftSize, weighting, held, heldChannels, sampleRate]);
  const range = frequencyRange(settings, sampleRate);
  const nyquist = sampleRate / 2;
  const frequencyStep = Math.min(1, (range.maximum - range.minimum) / 10);
  const select = (value: string, options: { id: string; name: string }[], onChange: (v: string) => void) =>
    <NodeSelect value={value} options={options} onChange={onChange} accent="var(--audio)" showEmpty={false} />;
  const field = (label: string, control: ReactNode) => <div style={{ flex: 1, minWidth: 0 }}>
    <div style={{ fontSize: 9, color: 'var(--text-muted)', marginBottom: 4 }}>{label}</div>{control}
  </div>;
  const visible = visibleFrequencyChannels(settings, inputChannels);
  const hold = (channel: number) => {
    const live = traces[channel];
    if (!live?.decibels.length) return;
    const held = { ...live, decibels: [...live.decibels] };
    if (settings.layout === 'single') patch({ held });
    else patch({ heldChannels: [...settings.heldChannels.filter(h => h.channel !== channel), held] });
  };
  const clear = (channel: number) => settings.layout === 'single' ? patch({ held: null })
    : patch({ heldChannels: settings.heldChannels.filter(h => h.channel !== channel), held: settings.held?.channel === channel ? null : settings.held });
  const columns = settings.layout === 'stacked' && !collapsed ? settings.plotsPerRow : 1;
  const plotWidth = columns > 1 ? GRID_PLOT_WIDTH : WIDTH;
  return <div style={{ width: plotWidth * columns + GRID_GAP * (columns - 1) + 16, position: 'relative', background: 'var(--surface)',
    border: `1px solid ${selected ? 'var(--audio)' : 'var(--border)'}`, borderTop: '3px solid var(--audio)',
    borderRadius: 'var(--radius)', boxShadow: 'var(--shadow-node)', zIndex: showSettings ? 9999 : undefined }}>
    <NodeHandle nodeId={id} label="Audio In" direction="in" colour="var(--audio)" index={0} total={1} anchor="spectrum" portBodyRef={body} />
    <NodeHeader title={settings.customName || 'FREQUENCY ANALYSIS'} accent="var(--audio)"
      rename={{ value: settings.customName, placeholder: 'Frequency Analysis', onCommit: name => patch({ customName: name }) }}
      showSettings={showSettings} onToggleSettings={toggleSettings} onDelete={handleDelete} collapsed={collapsed} onToggleCollapsed={toggleCollapsed} />
    {!collapsed && <div ref={body} className="nodrag nowheel" onPointerDown={e => e.stopPropagation()} style={{ padding: 7 }}>
      <div style={{ display: 'flex', gap: 8, marginBottom: 8 }}>
        {field('Window', select(settings.window, WINDOWS, v => patch({ window: v })))}
        {field('FFT length', select(String(settings.fftSize), FFT_SIZES.map(n => ({ id: String(n), name: `${n} points` })), v => patch({ fftSize: Number(v) })))}
        {field('Welch averages', select(String(settings.averages), [2, 4, 8, 16].map(n => ({ id: String(n), name: `${n} segments` })), v => patch({ averages: Number(v) })))}
        {field('Weighting', <div data-frequency-weighting>{select(settings.weighting, [...WEIGHTINGS], v => patch({ weighting: v as FrequencyWeighting }))}</div>)}
      </div>
      <div style={{ display: 'flex', alignItems: 'center', gap: 6, marginBottom: 7 }}>
        <button style={{ ...button, color: settings.layout === 'single' ? 'var(--audio)' : undefined }} aria-pressed={settings.layout === 'single'} onClick={() => patch({ layout: 'single' })}>Single channel</button>
        <button style={{ ...button, color: settings.layout === 'stacked' ? 'var(--audio)' : undefined }} aria-pressed={settings.layout === 'stacked'} onClick={() => patch({ layout: 'stacked' })}>Subplots</button>
        <span style={{ marginLeft: 'auto', fontSize: 9, color: 'var(--text-muted)' }}>{inputChannels} input ch</span>
      </div>
      {settings.layout === 'stacked' && <div style={{ marginBottom: 8 }}>
        <div style={{ display: 'flex', gap: 6, marginBottom: 6 }}>
          <button style={button} aria-pressed={settings.selectedChannels === null} onClick={() => patch({ selectedChannels: null })}>All channels</button>
          <button style={button} onClick={() => patch({ selectedChannels: [] })}>None</button>
          <div data-frequency-columns style={{ marginLeft: 'auto', display: 'flex', alignItems: 'center', gap: 6 }}>
            <span style={{ fontSize: 10, color: 'var(--text-muted)' }}>Plots per row</span>
            <div style={{ width: 62 }}>{select(String(settings.plotsPerRow),
              Array.from({ length: 8 }, (_, i) => ({ id: String(i + 1), name: String(i + 1) })),
              value => patch({ plotsPerRow: Number(value) }))}</div>
          </div>
        </div>
        <div style={{ display: 'flex', flexWrap: 'wrap', gap: '5px 10px', maxHeight: 90, overflowY: 'auto' }}>
          {Array.from({ length: inputChannels }, (_, channel) => <div key={channel}>
            <Checkbox label={`Ch ${channel + 1}`} checked={visible.includes(channel)} accent="var(--audio)" onChange={checked => patch({
              selectedChannels: checked ? [...visible, channel].sort((a, b) => a - b) : visible.filter(c => c !== channel),
            })} />
          </div>)}
        </div>
      </div>}
      <div data-port-anchor="spectrum" data-spectrum-columns={columns} style={{ maxHeight: settings.layout === 'stacked' ? 570 : undefined,
        overflowY: settings.layout === 'stacked' ? 'auto' : undefined, display: 'grid', gridTemplateColumns: `repeat(${columns}, minmax(0, 1fr))`, gap: GRID_GAP }}>
        {visible.map(channel => <SpectrumPlot key={channel} settings={settings} channel={channel}
          live={traces[channel] ?? null} sampleRate={sampleRate} inputChannels={inputChannels} canvasWidth={plotWidth}
          held={settings.layout === 'single' ? settings.held : settings.heldChannels.find(h => h.channel === channel) ?? (settings.held?.channel === channel ? settings.held : null)}
          offsetsByGrid={offsetsByGrid} onHold={hold} onClear={clear} />)}
        {!visible.length && <div style={{ gridColumn: '1 / -1', padding: 25, fontSize: 11, color: 'var(--text-muted)' }}>{inputChannels ? 'Select channels to view their spectra' : 'Connect an audio signal'}</div>}
      </div>
      <div style={{ display: 'flex', gap: 8, alignItems: 'end', marginTop: 6 }}>
        {settings.layout === 'single' && field(`Channel (${inputChannels} input)`, select(String(settings.channel), Array.from({ length: Math.max(1, inputChannels, settings.channel + 1) }, (_, i) => ({ id: String(i), name: `Ch ${i + 1}${i >= inputChannels ? ' (unavailable)' : ''}` })), v => patch({ channel: Number(v) })))}
        {field('From (Hz)', <ValueBox value={range.minimum} min={0} max={range.maximum - frequencyStep} step={frequencyStep} width={80}
          onCommit={v => patch({ freqMin: v, freqMax: range.maximum })} accent="var(--audio)" />)}
        {field('To (Hz)', <ValueBox value={range.maximum} min={range.minimum + frequencyStep} max={nyquist} step={frequencyStep} width={80}
          onCommit={v => patch({ freqMin: range.minimum, freqMax: v })} accent="var(--audio)" />)}
        {field('Frequency axis', select(settings.scale, [{ id: 'linear', name: 'Linear' }, { id: 'log', name: 'Log' }], v => patch({ scale: v as 'linear' | 'log' })))}
      </div>
      <div style={{ display: 'flex', alignItems: 'center', gap: 6, marginTop: 7 }}>
        <button style={button} onClick={() => patch({ freqMin: 0, freqMax: nyquist })}>Full range</button>
        <button style={button} onClick={() => patch({ freqMin: 20, freqMax: Math.min(20000, nyquist) })}>20 Hz–20 kHz</button>
        {settings.scale === 'log' && settings.freqMin === 0 && <span style={{ fontSize: 9, color: 'var(--text-muted)' }}>Log starts at {hz(range.minimum)} Hz; DC hidden</span>}
      </div>
    </div>}
    {showSettings && <div className="nodrag nowheel" onPointerDown={e => e.stopPropagation()} style={{ position: 'absolute', left: '100%', top: 0, marginLeft: 6,
      width: 270, padding: 12, background: 'var(--surface2)', border: '1px solid var(--border-hi)', borderRadius: 'var(--radius)', boxShadow: 'var(--shadow-panel)' }}>
      <SettingsPanelHeader title="Frequency Analysis" onClose={closeSettings} onReset={() => patch({ ...FREQUENCY_DEFAULTS })} />
      <p style={{ fontSize: 10, color: 'var(--text-muted)', lineHeight: 1.6 }}>Welch one-sided power spectral density with periodic windows and 50% overlap. Power is averaged before conversion to dBFS/Hz. Weighting applies to live and held spectra. Z (Flat) retains DC on the linear axis.</p>
      <div style={{ display: 'flex', gap: 8 }}>
        {field('Minimum (dBFS/Hz)', <ValueBox value={settings.dbMin} min={-200} max={settings.dbMax - 1} width={90} onCommit={v => patch({ dbMin: v })} />)}
        {field('Maximum (dBFS/Hz)', <ValueBox value={settings.dbMax} min={settings.dbMin + 1} max={20} width={90} onCommit={v => patch({ dbMax: v })} />)}
      </div>
      <p style={{ fontSize: 10, color: 'var(--text-muted)', lineHeight: 1.6 }}>Subplots gives each selected input channel its own axes, cursor and held reference. Plots per row arranges 1–8 charts in each row; the node widens to keep axes readable. All channels follows the input layout. FFT, window, frequency and dB ranges apply to every subplot.</p>
      <p style={{ fontSize: 10, color: 'var(--text-muted)', lineHeight: 1.6 }}>The history holds 65,536 samples per channel. At most eight channels refresh per 100 ms cycle; larger selections refresh in rotation. Held spectra preserve their original sample rate and FFT grid and are saved with the project.</p>
    </div>}
  </div>;
}
export default memo(FrequencyAnalysisNode);
