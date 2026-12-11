// Headless UI interaction check against the production bundle. No dependencies
// beyond Node 22+ and a locally installed Chrome/Edge. Uses a mocked native
// bridge; DSP correctness is exercised separately by AudioRoutingTests.
import { createServer } from 'node:http';
import { readFile, mkdir, writeFile } from 'node:fs/promises';
import { spawn } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import path from 'node:path';
import assert from 'node:assert/strict';

const root = fileURLToPath(new URL('../', import.meta.url));
const output = path.join(root, 'build', 'frequency-ui-check');
await mkdir(output, { recursive: true });
const mime = { '.html': 'text/html', '.js': 'text/javascript', '.css': 'text/css' };
const server = createServer(async (req, res) => {
  try {
    const relative = decodeURIComponent(new URL(req.url, 'http://localhost').pathname).replace(/^\/+/, '') || 'index.html';
    const file = path.resolve(root, 'UI', 'dist', relative);
    if (!file.startsWith(path.join(root, 'UI', 'dist') + path.sep)) { res.writeHead(403).end(); return; }
    res.setHeader('Content-Type', mime[path.extname(file)] || 'application/octet-stream');
    res.end(await readFile(file));
  } catch { res.writeHead(404).end(); }
});
await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
const browserPath = process.env.AUDIOSIM_TEST_BROWSER || 'C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe';
const browser = spawn(browserPath, ['--headless=new', '--disable-gpu', '--no-first-run', '--no-default-browser-check',
  '--remote-debugging-port=0', `--user-data-dir=${path.join(output, 'browser-profile')}`, 'about:blank'],
  { windowsHide: true, stdio: ['ignore', 'ignore', 'pipe'] });
let socket;
try {
  const endpoint = await new Promise((resolve, reject) => {
    const timeout = setTimeout(() => reject(new Error('Browser did not start')), 15000);
    browser.once('error', reject);
    browser.stderr.on('data', data => {
      const match = data.toString().match(/DevTools listening on (ws:\/\/[^\s]+)/);
      if (match) { clearTimeout(timeout); resolve(match[1]); }
    });
  });
  const debugBase = new URL(endpoint); debugBase.protocol = 'http:'; debugBase.pathname = '/json/list';
  const pages = await (await fetch(debugBase)).json();
  socket = new WebSocket(pages.find(page => page.type === 'page').webSocketDebuggerUrl);
  await new Promise((resolve, reject) => { socket.onopen = resolve; socket.onerror = reject; });
  let sequence = 0;
  const pending = new Map(), errors = [];
  socket.onmessage = event => {
    const message = JSON.parse(event.data);
    if (message.id && pending.has(message.id)) {
      const { resolve, reject } = pending.get(message.id); pending.delete(message.id);
      if (message.error) reject(new Error(JSON.stringify(message.error))); else resolve(message.result);
    }
    if (message.method === 'Runtime.exceptionThrown') errors.push(message.params.exceptionDetails.text);
  };
  const call = (method, params = {}) => new Promise((resolve, reject) => {
    const id = ++sequence; pending.set(id, { resolve, reject }); socket.send(JSON.stringify({ id, method, params }));
  });
  const evaluate = async expression => {
    const result = await call('Runtime.evaluate', { expression, returnByValue: true, awaitPromise: true });
    if (result.exceptionDetails) throw new Error(JSON.stringify(result.exceptionDetails));
    return result.result.value;
  };
  const waitFor = async expression => {
    for (let attempt = 0; attempt < 100; ++attempt) {
      if (await evaluate(expression)) return;
      await new Promise(resolve => setTimeout(resolve, 50));
    }
    throw new Error(`Timed out waiting for ${expression}`);
  };
  const click = async label => {
    const found = await evaluate(`(() => {
      const element = [...document.querySelectorAll('button')].find(e => e.textContent.trim() === ${JSON.stringify(label)});
      if (!element || element.disabled) return false; element.click(); return true;
    })()`);
    assert.ok(found, `Button ${label} must be enabled`);
  };
  await call('Runtime.enable'); await call('Page.enable');
  await call('Emulation.setDeviceMetricsOverride', { width: 1360, height: 900, deviceScaleFactor: 1, mobile: false });
  await call('Page.navigate', { url: `http://127.0.0.1:${server.address().port}/` });
  await waitFor('!!window.__bridge && !!document.querySelector(".react-flow")');
  const graph = { nodes: [{ id: 'welch_ui_test', label: 'Frequency Analysis', nodeType: 29, x: 300, y: 60,
    ports: [{ id: 'welch_ui_test_Audio In_in', label: 'Audio In', type: 'audio', direction: 'input' }], settingsJson: '{}' }],
    connections: [], wraps: [], viewportX: 0, viewportY: 0, viewportZoom: 1 };
  await evaluate(`window.testMessages = []; window.__JUCE__ = {backend: {emitEvent: (_, m) => window.testMessages.push(m)}};
    window.__bridge.onGraphUpdate(${JSON.stringify(JSON.stringify(graph))});`);
  await waitFor(`!!document.querySelector('canvas[aria-label="Welch power spectral density"]')`);
  const snapshot = { nodeId: 'welch_ui_test', sr: 48000, fftSize: 2048, window: 'hann', channel: 0,
    inputChannels: 8, averages: 8, requestedAverages: 8, decibels: Array.from({ length: 1025 }, (_, i) => i === 43 ? -24 : -110).join(',') };
  const sendSpectrum = async snap => {
    await evaluate(`window.__bridge.onWelchSnapshot(${JSON.stringify(JSON.stringify([snap]))})`);
    await waitFor(`document.body.textContent.includes(${JSON.stringify(`${snap.averages}/${snap.requestedAverages} segments`)})`);
    await evaluate('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
  };
  await sendSpectrum(snapshot);
  const firstRender = await evaluate('document.querySelector("canvas").toDataURL()');
  await sendSpectrum(snapshot);
  assert.equal(await evaluate('document.querySelector("canvas").toDataURL()'), firstRender,
    'Drawing an identical spectrum must not accumulate alpha or leave old traces');
  await click('Hold spectrum');
  let captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  assert.equal(captured.held.decibels[43], -24);
  assert.equal(captured.held.sr, 48000);
  await sendSpectrum({ ...snapshot, decibels: snapshot.decibels.replace('-24', '-44') });
  // Held copy must not follow live updates.
  assert.equal((await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`)).held.decibels[43], -24);
  await click('Replace held');
  captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  assert.equal(captured.held.decibels[43], -44);
  await click('20 Hz–20 kHz');
  captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  assert.equal(captured.freqMin, 20); assert.equal(captured.freqMax, 20000);
  // Reload a saved reference with a different grid and a low-rate live view.
  graph.nodes[0].settingsJson = JSON.stringify({ ...captured, scale: 'log', freqMin: 0, freqMax: 20000 });
  await evaluate(`window.__bridge.onGraphUpdate(${JSON.stringify(JSON.stringify(graph))})`);
  await sendSpectrum({ ...snapshot, sr: 1500 });
  assert.ok(await evaluate('document.body.textContent.includes("Held: Ch 1 · 2048 points · Hann · 48000 Hz")'));
  await click('Full range');
  captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  assert.equal(captured.freqMax, 750);
  const screenshot = async name => {
    await evaluate('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
    const result = await call('Page.captureScreenshot', { format: 'png' });
    await writeFile(path.join(output, name), Buffer.from(result.data, 'base64'));
  };
  await screenshot('welch-dark.png');
  const togglePreferences = () => evaluate(`document.querySelector('button[aria-label="Preferences"]').dispatchEvent(new MouseEvent('mousedown', {bubbles:true}))`);
  await togglePreferences();
  await waitFor('!![...document.querySelectorAll("button")].find(e => e.textContent.trim() === "Light")');
  await click('Light'); await togglePreferences();
  await screenshot('welch-light.png');
  await click('Clear held');
  captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  assert.equal(captured.held, null);
  await click('Subplots');
  captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  assert.equal(captured.layout, 'stacked');
  const sendChannels = async (channels, inputChannels = 8, sr = 48000) => {
    const frames = channels.map(channel => ({ ...snapshot, layout: 'stacked', channel, inputChannels, sr,
      decibels: Array.from({ length: 1025 }, (_, i) => i === 20 + channel * 60 ? -22 - channel : -115).join(',') }));
    await evaluate(`window.__bridge.onWelchSnapshot(${JSON.stringify(JSON.stringify(frames))})`);
    await evaluate('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
  };
  await sendChannels([0, 1, 2, 3, 4, 5, 6, 7]);
  await waitFor('document.querySelectorAll("[data-spectrum-channel]").length === 8');
  assert.notEqual(await evaluate('document.querySelectorAll("canvas")[0].toDataURL()'),
    await evaluate('document.querySelectorAll("canvas")[1].toDataURL()'), 'Subplots must draw different spectra for different channels');
  const clickChannel = (channel, label) => evaluate(`(() => {
    const plot = document.querySelector('[data-spectrum-channel="${channel}"]');
    const button = [...plot.querySelectorAll('button')].find(e => e.textContent.trim() === ${JSON.stringify(label)});
    if (!button || button.disabled) throw new Error('Missing enabled per-channel button'); button.click();
  })()`);
  await clickChannel(0, 'Hold spectrum'); await clickChannel(1, 'Hold spectrum');
  captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  assert.equal(captured.heldChannels.find(h => h.channel === 0).decibels[20], -22);
  assert.equal(captured.heldChannels.find(h => h.channel === 1).decibels[80], -23);
  const setPlotsPerRow = async columns => {
    await evaluate(`document.querySelector('[data-frequency-columns] .nodrag > div').click()`);
    await evaluate(`(() => {
      const option = [...document.querySelectorAll('[data-frequency-columns] .nodrag > div + div > div')]
        .find(e => e.querySelector('span')?.textContent === ${JSON.stringify(String(columns))});
      if (!option) throw new Error('Missing plots-per-row option'); option.click();
    })()`);
    await waitFor(`!!document.querySelector('[data-spectrum-columns="${columns}"]')`);
    await evaluate('new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(resolve)))');
  };
  for (const columns of [2, 3, 4, 8, 1, 2]) {
    await setPlotsPerRow(columns);
    const rectangles = await evaluate(`[...document.querySelectorAll('[data-spectrum-channel]')].map(e => {
      const r = e.getBoundingClientRect(); return {x: r.x, y: r.y, width: r.width};
    })`);
    assert.equal(rectangles.length, 8);
    for (let i = 0; i < rectangles.length; ++i) {
      const firstInRow = Math.floor(i / columns) * columns;
      assert.ok(Math.abs(rectangles[i].y - rectangles[firstInRow].y) < 1, `${columns} plots per row must share a row`);
      if (i % columns) assert.ok(rectangles[i].x > rectangles[i - 1].x, 'Columns must progress from left to right');
      if (i >= columns) assert.ok(rectangles[i].y > rectangles[i - columns].y, 'Remaining channels must wrap to subsequent rows');
    }
    // Rearranging a stopped capture must retain live data and held references,
    // without waiting for a fresh native FFT snapshot.
    assert.ok(await evaluate(`!document.querySelector('[data-spectrum-channel="0"] button').disabled`));
    captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
    assert.equal(captured.plotsPerRow, columns);
    assert.equal(captured.heldChannels.find(h => h.channel === 1).decibels[80], -23);
  }
  await evaluate(`(() => {
    const canvas = document.querySelector('[data-spectrum-channel="1"] canvas');
    const r = canvas.getBoundingClientRect();
    canvas.dispatchEvent(new MouseEvent('mousemove', {clientX: r.left + (48 + (canvas.width - 14 - 48) / 2) * r.width / canvas.width, bubbles: true}));
  })()`);
  await waitFor(`document.querySelector('[data-spectrum-channel="1"]').textContent.includes('Hz · Live')`);
  const cursorReadout = await evaluate(`document.querySelector('[data-spectrum-channel="1"]').textContent`);
  const cursorFrequency = cursorReadout.match(/([\d.]+) Hz · Live/);
  // MouseEvent coordinates are integer CSS pixels; allow one plot pixel's
  // quantisation around the geometric midpoint of the 1–750 Hz log axis.
  assert.ok(cursorFrequency && Math.abs(Number(cursorFrequency[1]) - Math.sqrt(750)) < 1,
    `Resized canvas cursor must match its frequency axis: ${cursorReadout}`);
  await screenshot('welch-grid-two-columns.png');
  const savedSubplots = structuredClone(captured);
  await clickChannel(0, 'Clear held');
  captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  assert.deepEqual(captured.heldChannels.map(h => h.channel), [1], 'Clearing one subplot must retain other channel references');
  await evaluate(`document.querySelector('[data-spectrum-channel="1"] canvas').dispatchEvent(new MouseEvent('mousemove', {clientX: 650, bubbles: true}))`);
  await waitFor(`document.querySelector('[data-spectrum-channel="1"]').textContent.includes('Live ')`);
  // Channel checkboxes, empty selection, and restoration through native graph updates.
  await evaluate(`[...document.querySelectorAll('label')].find(e => e.textContent.trim() === 'Ch 2').querySelector('div').click()`);
  await waitFor('document.querySelectorAll("[data-spectrum-channel]").length === 7');
  captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  assert.ok(!captured.selectedChannels.includes(1));
  await click('None'); await waitFor('document.querySelectorAll("canvas").length === 0');
  await click('All channels'); await waitFor('document.querySelectorAll("canvas").length === 8');
  graph.nodes[0].settingsJson = JSON.stringify({ ...savedSubplots, selectedChannels: [0, 1] });
  await evaluate(`window.__bridge.onGraphUpdate(${JSON.stringify(JSON.stringify(graph))})`);
  await sendChannels([0, 1]);
  await waitFor('document.querySelectorAll("canvas").length === 2');
  assert.ok(await evaluate(`!!document.querySelector('[data-spectrum-columns="2"]')`), 'Saved plots-per-row must survive graph reload');
  await waitFor(`document.querySelector('[data-spectrum-channel="1"]').textContent.includes('Held: Ch 2')`);
  await screenshot('welch-subplots-light.png');
  // A shrinking input layout must remove the disconnected channel's old live plot.
  await sendChannels([0], 1, 1500);
  await waitFor('document.querySelectorAll("canvas").length === 1');
  await evaluate(`window.__bridge.onWelchSnapshot(${JSON.stringify(JSON.stringify([{ ...snapshot, layout: 'stacked', sr: 1500, channel: -1, inputChannels: 0, averages: 0, decibels: '' }]))})`);
  await waitFor('document.querySelectorAll("canvas").length === 0');
  await click('Single channel');
  await sendSpectrum({ ...snapshot, sr: 1500, inputChannels: 0, averages: 0, decibels: '' });
  // Check a live and held spectrum at the same physical frequency on two FFT grids.
  const reference = { sr: 12800, fftSize: 256, channel: 0, window: 'hann', averages: 8,
    decibels: Array.from({ length: 129 }, (_, bin) => bin === 2 ? -50 : -90) };
  graph.nodes[0].settingsJson = JSON.stringify({ fftSize: 256, freqMax: 1000, held: reference });
  await evaluate(`window.__bridge.onGraphUpdate(${JSON.stringify(JSON.stringify(graph))})`);
  await waitFor(`document.body.textContent.includes('Held: Ch 1 · 256 points · Hann · 12800 Hz')`);
  await sendSpectrum({ ...snapshot, sr: 25600, fftSize: 256, decibels: Array(129).fill(-60).join(',') });
  const moveFrequencyCursor = fraction => evaluate(`(() => {
    const canvas = document.querySelector('[data-spectrum-channel="0"] canvas');
    const r = canvas.getBoundingClientRect();
    const x = r.left + (48 + (canvas.width - 14 - 48) * ${fraction}) * r.width / canvas.width;
    canvas.dispatchEvent(new MouseEvent('mousemove', {clientX: x, bubbles: true}));
  })()`);
  const chooseWeighting = async label => {
    await evaluate(`document.querySelector('[data-frequency-weighting] .nodrag > div').click()`);
    await evaluate(`(() => {
      const option = [...document.querySelectorAll('[data-frequency-weighting] .nodrag > div + div > div')]
        .find(e => e.querySelector('span')?.textContent === ${JSON.stringify(label)});
      if (!option) throw new Error('Missing weighting option'); option.click();
    })()`);
  };
  const plotHash = () => evaluate(`new Promise(resolve => requestAnimationFrame(() => requestAnimationFrame(() => {
    const canvas = document.querySelector('[data-spectrum-channel="0"] canvas');
    const pixels = canvas.getContext('2d').getImageData(48, 22, canvas.width - 62, canvas.height - 50).data;
    resolve(pixels.reduce((hash, value) => Math.imul(hash ^ value, 16777619), 2166136261));
  })))`);
  await moveFrequencyCursor(0.1);
  await waitFor(`document.body.textContent.includes('Live -60.0 dBFS/Hz · Held -50.0 dBFS/Hz')`);
  const flatPlot = await plotHash();
  await chooseWeighting('A');
  await waitFor(`document.body.textContent.includes('Live -79.1 dBFS/Hz · Held -69.1 dBFS/Hz')`);
  assert.notEqual(await plotHash(), flatPlot, 'Weighting must redraw the plotted data without another native snapshot');
  await moveFrequencyCursor(0);
  await waitFor(`document.body.textContent.includes('Live −∞ dBFS/Hz · Held −∞ dBFS/Hz')`);
  await moveFrequencyCursor(0.1);
  await click('Replace held');
  captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  assert.equal(captured.weighting, 'a');
  assert.equal(captured.held.decibels[1], -60, 'Capture must store the raw PSD so switching or reloading cannot double-weight it');
  await chooseWeighting('Z (Flat)');
  await waitFor(`document.body.textContent.includes('Live -60.0 dBFS/Hz · Held -60.0 dBFS/Hz')`);
  graph.nodes[0].settingsJson = JSON.stringify(captured);
  await evaluate(`window.__bridge.onGraphUpdate(${JSON.stringify(JSON.stringify(graph))})`);
  await waitFor(`document.body.textContent.includes('Live -79.1 dBFS/Hz · Held -79.1 dBFS/Hz')`);
  // Verify the new audio modules against the same production bundle.
  await call('Emulation.setDeviceMetricsOverride', { width: 1760, height: 1100, deviceScaleFactor: 1, mobile: false });
  const audioPort = (id, label, direction, type = 'audio') => ({ id: `${id}_${label}_${direction === 'input' ? 'in' : 'out'}`, label, type, direction });
  const modules = [
    { id: 'test_rms', label: 'RMS', nodeType: 30, x: 50, y: 40, settingsJson: '{"windowMs":100}',
      ports: [audioPort('test_rms', 'Audio In', 'input'), audioPort('test_rms', 'Value Out', 'output', 'value')] },
    { id: 'test_mux', label: 'Mux', nodeType: 31, x: 420, y: 40, settingsJson: '{"portCount":2}',
      ports: [audioPort('test_mux', 'Audio In', 'input'), audioPort('test_mux', 'Audio In 2', 'input'), audioPort('test_mux', 'Audio Out', 'output')] },
    { id: 'test_demux', label: 'Demux', nodeType: 32, x: 50, y: 430, settingsJson: '{"widths":[2,3]}',
      ports: [audioPort('test_demux', 'Audio In', 'input'), audioPort('test_demux', 'Audio Out', 'output'), audioPort('test_demux', 'Audio Out 2', 'output')] },
    { id: 'test_eq', label: 'Parametric EQ', nodeType: 33, x: 790, y: 40, settingsJson: '{}',
      ports: [audioPort('test_eq', 'Audio In', 'input'), audioPort('test_eq', 'Audio Out', 'output')] },
    { id: 'test_display', label: 'Value Display', nodeType: 34, x: 420, y: 430, settingsJson: '{}',
      ports: [audioPort('test_display', 'Value In', 'input', 'value')] },
  ];
  const numericConnections = [{ id: 'rms_value_wire', sourceNodeId: 'test_rms', sourcePortId: 'test_rms_Value Out_out', targetNodeId: 'test_display', targetPortId: 'test_display_Value In_in' }];
  await evaluate(`window.__bridge.onPaxList(${JSON.stringify(JSON.stringify({ paxItems: [{name: 'Amp', nodeType: 2, audioInputs: 1, audioOutputs: 1, params: []}] }))});
    window.__bridge.onGraphUpdate(${JSON.stringify(JSON.stringify({ ...graph, nodes: modules, connections: numericConnections }))});`);
  await waitFor('document.querySelectorAll("[data-audio-module]").length === 5');
  for (const [category, names] of [['Channel Routing', ['Mux', 'Demux']], ['Measurement & Analysis', ['RMS', 'Value Display', 'Frequency Analysis']], ['Filters & EQ', ['Parametric EQ']], ['Gain', ['Amp']]]) {
    const contents = await evaluate(`(() => {
      const header = [...document.querySelectorAll('aside button')].find(e => e.textContent.includes(${JSON.stringify(category)}));
      return header?.parentElement.textContent ?? '';
    })()`);
    for (const name of names) assert.ok(contents.includes(name), `${name} must be grouped under ${category}`);
  }
  const moduleStatus = (id, status) => ({ id, midi: 0, l: 0, r: 0, portRms: [], notes: '', bytes: 0,
    isMk2: false, dmxValue: 0, paxReadOnly: [], genericValuePortValues: [], inChMask: 0, outChMask: 0, audioModule: status });
  const statuses = [
    moduleStatus('test_rms', { sampleRate: 48000, inputChannels: 2, inputWidths: [2], outputWidths: [], rms: [Math.SQRT1_2, 0.00001], rmsReady: true, windowSamples: 4800 }),
    moduleStatus('test_mux', { sampleRate: 48000, inputChannels: 5, inputWidths: [2, 3], outputWidths: [5], valid: true }),
    moduleStatus('test_demux', { sampleRate: 48000, inputChannels: 5, inputWidths: [5], outputWidths: [2, 3], requiredChannels: 5, valid: true }),
    moduleStatus('test_eq', { sampleRate: 48000, inputChannels: 5, inputWidths: [5], outputWidths: [5], response: [[5, 0], [1000, 6], [23520, 0]], bypass: false }),
    moduleStatus('test_display', { sampleRate: 48000, inputChannels: 0, inputWidths: [], outputWidths: [], displayValues: [{key: 1, value: Math.SQRT1_2}, {key: 2, value: 0.00001}], valueOverflow: false }),
  ];
  await evaluate(`window.__bridge.onPortActivity(${JSON.stringify(JSON.stringify(statuses))})`);
  await waitFor(`document.querySelector('[data-audio-module="30"]').textContent.includes('-3.01')`);
  assert.ok(await evaluate(`document.querySelector('[data-audio-module="30"]').textContent.includes('-100.00')`), 'RMS must retain quiet-channel precision');
  assert.ok(await evaluate(`document.querySelector('[data-audio-module="31"]').textContent.includes('5 ch')`));
  assert.ok(await evaluate(`!!document.querySelector('svg[aria-label="EQ frequency response"] polyline')`));
  const editModuleNumber = async (type, index, value) => {
    await evaluate(`document.querySelectorAll('[data-audio-module="${type}"] span.nodrag[title^="Drag up/down"]')[${index}].dispatchEvent(new MouseEvent('dblclick', {bubbles: true}))`);
    await waitFor(`!!document.querySelector('[data-audio-module="${type}"] input')`);
    await evaluate(`(() => { const input = document.querySelector('[data-audio-module="${type}"] input'); input.focus(); input.select(); })()`);
    await call('Input.insertText', { text: String(value) });
    await call('Input.dispatchKeyEvent', { type: 'keyDown', key: 'Enter', code: 'Enter', windowsVirtualKeyCode: 13 });
    await waitFor(`!document.querySelector('[data-audio-module="${type}"] input')`);
    return evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  };
  assert.equal((await editModuleNumber(30, 0, 37)).windowMs, 37);
  assert.equal((await editModuleNumber(31, 0, 4)).portCount, 4);
  captured = await editModuleNumber(33, 2, -9);
  assert.equal(captured.bands[0].gainDb, -9, 'EQ gain must commit the actual edited band');
  await waitFor(`document.querySelector('[data-display-key="2"]').textContent === '0.0000100000'`);
  const chooseDisplayFormat = async label => {
    await evaluate(`document.querySelector('[data-value-format] .nodrag > div').click()`);
    await evaluate(`(() => {
      const option = [...document.querySelectorAll('[data-value-format] .nodrag > div + div > div')].find(e => e.querySelector('span')?.textContent === ${JSON.stringify(label)});
      if (!option) throw new Error('Missing value-display format'); option.click();
    })()`);
  };
  await chooseDisplayFormat('Scientific');
  await waitFor(`document.querySelector('[data-display-key="2"]').textContent === '1.00000e-5'`);
  await chooseDisplayFormat('Amplitude dB');
  await waitFor(`document.querySelector('[data-display-key="1"]').textContent === '-3.0103 dB'`);
  await waitFor(`document.querySelector('[data-display-key="2"]').textContent === '-100 dB'`);
  captured = await editModuleNumber(34, 0, 4);
  assert.equal(captured.displayFormat, 'db'); assert.equal(captured.displayDigits, 4);
  await waitFor(`document.querySelector('[data-display-key="1"]').textContent === '-3.01 dB'`);
  modules[4].settingsJson = JSON.stringify(captured);
  await evaluate(`[...document.querySelectorAll('[data-audio-module="32"] button')].find(e => e.textContent.trim() === 'Split to mono').click()`);
  captured = await evaluate(`JSON.parse(window.testMessages.filter(m => m.type === 'commitSettingsChange').at(-1).settings)`);
  assert.deepEqual(captured.widths, [1, 1, 1, 1, 1]);
  statuses[2].audioModule.valid = false; statuses[2].audioModule.requiredChannels = 2;
  await evaluate(`window.__bridge.onPortActivity(${JSON.stringify(JSON.stringify(statuses))})`);
  await waitFor(`!!document.querySelector('[data-audio-module="32"] [role="alert"]')`);
  await screenshot('audio-modules-light.png');
  await evaluate(`window.__bridge.onGraphUpdate(${JSON.stringify(JSON.stringify({ ...graph, nodes: modules, connections: numericConnections }))})`);
  await waitFor(`document.querySelector('[data-value-format]').textContent.includes('Amplitude dB')`);
  statuses[4].audioModule.displayValues = [];
  await evaluate(`window.__bridge.onPortActivity(${JSON.stringify(JSON.stringify(statuses))})`);
  await waitFor(`!document.querySelector('[data-display-key]') && document.querySelector('[data-audio-module="34"]').textContent.includes('Waiting for numeric values')`);
  // Exercise the typed CAN graph, then the device setup and CSV export dialog.
  const rpm = { key: '0/0x100/RPM', id: '0x100', channel: 0, message: 'Engine', name: 'RPM', unit: 'rpm' };
  const temperature = { key: '0/0x100/Temperature', id: '0x100', channel: 0, message: 'Engine', name: 'Temperature', unit: '°C' };
  const port = { enabled: true, mode: 'fd', arbitration: 500000, data: 2000000, dbc: 'D:/test/powertrain.dbc', dbcError: '', frames: 8, matched: 8, busCode: 0 };
  const canState = { sdk: 'D:/Software/ZCANPRO', index: 0, link: 'listening', message: '', elapsedUs: 3800000,
    connectionRevision: 1, dbcRevision: 1,
    channels: [port, { ...port, enabled: false, dbc: '', frames: 0, matched: 0 }], watched: [],
    recording: { phase: 'idle', error: '', folder: '', signalRows: 0, audioFrames: 0 } };
  const pushCan = (event, payload) => evaluate(`window.__bridge[${JSON.stringify(event)}](${JSON.stringify(JSON.stringify(payload))})`);
  await evaluate("window.__bridge.onStandaloneMode('true')");
  await pushCan('onCanState', canState);
  await pushCan('onCanCatalog', [rpm, temperature]);
  const canNode = (id, label, nodeType, x, y, ports, settings = {}) =>
    ({ id, label, nodeType, x, y, ports, settingsJson: JSON.stringify(settings) });
  const canNodes = [
    canNode('can_bus', 'CAN Input', 35, 25, 45, [audioPort('can_bus', 'CAN Frames', 'output', 'can-frames')]),
    canNode('dbc_decoder', 'DBC Decoder', 36, 380, 45, [audioPort('dbc_decoder', 'CAN Frames', 'input', 'can-frames'),
      audioPort('dbc_decoder', 'CAN Signal', 'output', 'can-signal')]),
    canNode('can_display', 'CAN Display', 37, 735, 45, [audioPort('can_display', 'CAN Signal', 'input', 'can-signal')]),
    canNode('can_conversion', 'CAN Resampler', 38, 735, 400, [audioPort('can_conversion', 'CAN Signal', 'input', 'can-signal'),
      audioPort('can_conversion', 'Audio In', 'input'), audioPort('can_conversion', 'Audio Out', 'output'), audioPort('can_conversion', 'Audio Out 2', 'output')]),
    canNode('wave_writer', 'WAV Recorder', 39, 1100, 625, [audioPort('wave_writer', 'Audio In', 'input')]),
    { ...modules[3], x: 170, y: 385 },
    canNode('record_mux', 'Mux', 31, 1100, 375, [audioPort('record_mux', 'Audio In', 'input'),
      audioPort('record_mux', 'Audio In 2', 'input'), audioPort('record_mux', 'Audio Out', 'output')]),
  ];
  const wire = (id, sourceNodeId, out, targetNodeId, input) => ({ id, sourceNodeId, targetNodeId,
    sourcePortId: `${sourceNodeId}_${out}_out`, targetPortId: `${targetNodeId}_${input}_in` });
  const canWires = [
    wire('can_frames_wire', 'can_bus', 'CAN Frames', 'dbc_decoder', 'CAN Frames'),
    wire('can_display_wire', 'dbc_decoder', 'CAN Signal', 'can_display', 'CAN Signal'),
    wire('can_convert_wire', 'dbc_decoder', 'CAN Signal', 'can_conversion', 'CAN Signal'),
    wire('audio_sync_wire', 'test_eq', 'Audio Out', 'can_conversion', 'Audio In'),
    wire('audio_rec_wire', 'can_conversion', 'Audio Out 2', 'record_mux', 'Audio In'),
    wire('can_pcm_wire', 'can_conversion', 'Audio Out', 'record_mux', 'Audio In 2'),
    wire('mux_wav_wire', 'record_mux', 'Audio Out', 'wave_writer', 'Audio In'),
  ];
  await pushCan('onGraphUpdate', { ...graph, nodes: canNodes, connections: canWires });
  await waitFor(`document.querySelectorAll('[data-can-module]').length === 5`);
  const checkEdgeColors = async () => {
    const colors = await evaluate(`['can-frames', 'can-signal', 'audio'].map(type =>
      getComputedStyle(document.querySelector('.edge-' + type + ' .react-flow__edge-path')).stroke)`);
    assert.equal(new Set(colors).size, 3, 'CAN frames, decoded CAN signals and audio need distinct wire colors');
  };
  await waitFor(`!!document.querySelector('.edge-can-frames .react-flow__edge-path')`);
  await checkEdgeColors();
  const canStatus = [
    moduleStatus('dbc_decoder', { inputChannels: 0, sampleRate: 48000, inputWidths: [], outputWidths: [], canChannel: 0 }),
    moduleStatus('can_display', { inputChannels: 0, sampleRate: 48000, inputWidths: [], outputWidths: [], canKey: rpm.key,
      canPoints: [[1000000, 1000], [1150000, 1400], [1350000, 1575]], canGeneration: 1, canNow: 1360000 }),
    moduleStatus('can_conversion', { inputChannels: 1, sampleRate: 48000, inputWidths: [1], outputWidths: [1, 1],
      canKey: rpm.key, canHardwareTime: true, canValid: true, canPcm: 1575 }),
    moduleStatus('wave_writer', { inputChannels: 2, sampleRate: 48000, inputWidths: [2], outputWidths: [],
      wav: { phase: 'idle', error: '', path: '', frames: 0, segments: 0, missing: 0 } }),
  ];
  await pushCan('onPortActivity', canStatus);
  await waitFor(`document.querySelector('[data-can-module="37"]').textContent.includes('1575 rpm')`);
  const selectField = (selector, value) => evaluate(`(() => {
    const select = document.querySelector(${JSON.stringify(selector)});
    select.value = ${JSON.stringify(value)};
    select.dispatchEvent(new Event('change', { bubbles: true }));
  })()`);
  await selectField('[aria-label="DBC signal"]', rpm.key);
  const changedSettings = () => evaluate(`window.testMessages.filter(message => message.type === 'commitSettingsChange').at(-1)`);
  assert.equal(JSON.parse((await changedSettings()).settings).signalKey, rpm.key);
  await selectField('[data-can-module="38"] select', 'linear');
  assert.equal(JSON.parse((await changedSettings()).settings).method, 'linear');
  await click('Record WAV…');
  const lastWav = () => evaluate(`window.testMessages.filter(message => message.type === 'wavRecorder').at(-1)`);
  assert.deepEqual(await lastWav(), { type: 'wavRecorder', nodeId: 'wave_writer', action: 'record' });
  canStatus[3].audioModule.wav.phase = 'recording';
  await pushCan('onPortActivity', canStatus);
  await waitFor(`!!document.querySelector('[data-wav-phase="recording"]')`);
  await click('Stop recording');
  assert.deepEqual(await lastWav(), { type: 'wavRecorder', nodeId: 'wave_writer', action: 'stop' });
  canStatus[3].audioModule.wav = { phase: 'saved', error: '', path: 'D:/test/combined.wav', frames: 48000, segments: 1, missing: 0 };
  await pushCan('onPortActivity', canStatus);
  await waitFor(`!!document.querySelector('[data-wav-phase="saved"]')`);
  await screenshot('can-graph-light.png');
  await click('CAN Setup');
  await waitFor(`document.querySelector('[aria-label="CAN workspace"]')?.offsetWidth > 0`);
  const panelText = await evaluate(`document.querySelector('[aria-label="CAN workspace"]').textContent`);
  for (const label of ['Port Types', 'CAN0', 'CAN1', 'USBCANFD-200U', 'Classical CAN', 'CAN FD (ISO)'])
    assert.ok(panelText.includes(label), `Missing CAN control ${label}`);
  assert.equal(await evaluate(`document.querySelector('.can-record button.can-primary').disabled`), true);
  await evaluate(`document.querySelector('input[aria-label="Select CAN0 · Engine.RPM"]').click()`);
  const lastCanAction = () => evaluate(`window.testMessages.filter(message => message.type === 'canAction').at(-1)`);
  assert.deepEqual((await lastCanAction()).args.keys, [rpm.key]);
  const batch = { values: [[rpm.key, 1500000, 1000, 0], [rpm.key, 2700000, 1350, 0], [rpm.key, 3600000, 1575, 0]],
    latest: [[rpm.key, 3600000, 1575, 0], [temperature.key, 3600000, 42.3, 0]],
    frames: [[1, 3600000, 0, '0x100', 'CAN FD + BRS', 9, 12, '803E7F800000000000000000', true]] };
  await pushCan('onCanBatch', batch);
  await waitFor(`document.querySelector('[data-can-signal="0/0x100/RPM"]')?.textContent.includes('1575rpm')`);
  assert.ok(await evaluate(`document.querySelector('[data-can-signal="0/0x100/Temperature"]').textContent.includes('42.3°C')`));
  await waitFor(`!!document.querySelector('.can-plots canvas')`);
  await screenshot('can-workspace-light.png');
  await click('Start recording');
  let canAction = await lastCanAction();
  assert.equal(canAction.action, 'record');
  assert.equal(canAction.args.joint, false);
  assert.deepEqual(canAction.args.keys, [rpm.key]);
  await click('Raw frames');
  await waitFor(`document.querySelector('.can-raw tbody')?.textContent.includes('0x100CAN FD + BRS91280 3E')`);
  await click('Signals');
  await click('CAN + Audio');
  assert.equal(await evaluate(`document.querySelector('.can-record button.can-primary').disabled`), true);
  const choose = async (index, value) => {
    await evaluate(`(() => {
      const select = document.querySelectorAll('.can-joint-fields select')[${index}];
      select.value = ${JSON.stringify(value)};
      select.dispatchEvent(new Event('change', { bubbles: true }));
    })()`);
  };
  await choose(0, 'test_eq/test_eq_Audio Out_out');
  await choose(1, rpm.key);
  await click('Start recording');
  canAction = await lastCanAction();
  assert.equal(canAction.action, 'record');
  assert.equal(canAction.args.joint, true);
  assert.equal(canAction.args.node, 'test_eq');
  assert.equal(canAction.args.port, 'test_eq_Audio Out_out');
  assert.equal(canAction.args.rpm, rpm.key);
  assert.deepEqual(canAction.args.keys, [rpm.key]);
  await pushCan('onCanState', { ...canState, watched: [rpm.key], recording: { ...canState.recording, phase: 'recording' } });
  await waitFor(`!!document.querySelector('[data-recording-phase="recording"]')`);
  await click('Back to graph');
  await waitFor(`!document.querySelector('dialog[open]') && document.querySelector('.react-flow').offsetWidth > 0`);
  await click('CAN Setup');
  await click('Stop recording');
  assert.equal((await lastCanAction()).action, 'stop');
  await pushCan('onCanState', { ...canState, watched: [rpm.key], recording: { ...canState.recording, phase: 'saved', signalRows: 10, audioFrames: 48000 } });
  await waitFor(`document.querySelector('[data-recording-phase="saved"]').textContent.includes('48,000 audio frames')`);
  await pushCan('onCanState', { ...canState, watched: [rpm.key], dbcRevision: 2 });
  await waitFor(`!document.querySelector('[data-can-signal="0/0x100/RPM"]').textContent.includes('1575')`);
  assert.deepEqual(errors, [], 'UI must have no runtime exceptions');
  console.log('PASS: typed and colored CAN graph, DBC selection, resampling, WAV controls, and CAN setup with CSV and joint recording');
  console.log('PASS: module categories, RMS numeric precision, Value Display formats and precision, display restoration and clearing, Mux ports, Demux controls, EQ response and parameters');
  console.log('PASS: live PSD, hold/replace/clear, subplots, 1/2/3/4/8-column grid geometry and cursor, per-channel holds, channel selection, save/reload, input shrink/disconnect, low-rate range, dark/light rendering');
  console.log('PASS: weighting switch, plot and cursor updates on distinct FFT grids, DC, raw hold and settings reload');
  console.log(`Screenshots: ${output}`);
} finally {
  if (socket) socket.close();
  browser.kill();
  server.close();
}
