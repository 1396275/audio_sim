import type { FrequencyWeighting } from './FrequencyAnalysisSettings';

// Common poles of the IEC 61672-1 Annex E curves.
const lowPoleSquared = 20.6 ** 2;
const highPoleSquared = 12194 ** 2;
function cMagnitude(frequencyHz: number) {
  const f2 = frequencyHz ** 2;
  return highPoleSquared * f2 / ((f2 + lowPoleSquared) * (f2 + highPoleSquared));
}

function aMagnitude(frequencyHz: number) {
  const f2 = frequencyHz ** 2;
  return cMagnitude(frequencyHz) * f2 / Math.sqrt((f2 + 107.7 ** 2) * (f2 + 737.9 ** 2));
}

// Legacy IEC 60651 B weighting and IEC 60537 D weighting.
function bMagnitude(frequencyHz: number) {
  return cMagnitude(frequencyHz) * frequencyHz / Math.sqrt(frequencyHz ** 2 + 158.5 ** 2);
}

function dMagnitude(frequencyHz: number) {
  const f2 = frequencyHz ** 2;
  const numerator = (1037918.48 - f2) ** 2 + 1080768.16 * f2;
  const resonance = (9837328 - f2) ** 2 + 11723776 * f2;
  return frequencyHz * Math.sqrt(numerator / (resonance * (f2 + 79919.29) * (f2 + 1345600)));
}

function biquadMagnitude(cos: number, sin: number, b0: number, b1: number, b2: number, a1: number, a2: number) {
  return Math.hypot(b1 + (b0 + b2) * cos, (b0 - b2) * sin)
    / Math.hypot(a1 + (1 + a2) * cos, (1 - a2) * sin);
}

function kMagnitude(frequencyHz: number) {
  // ITU-R BS.1770, Annex 1, Tables 1 and 2. Extend the 48 kHz reference
  // response above its Nyquist frequency with the high-frequency plateau.
  const omega = Math.PI * Math.min(frequencyHz, 24000) / 24000;
  const cos = Math.cos(omega), sin = Math.sin(omega);
  const shelf = biquadMagnitude(cos, sin, 1.53512485958697, -2.69169618940638, 1.19839281085285,
    -1.69065929318241, 0.73248077421585);
  const highPass = biquadMagnitude(cos, sin, 1, -2, 1, -1.99004745483398, 0.99007225036621);
  return shelf * highPass;
}

function itu468Magnitude(frequencyHz: number) {
  // Transfer function of the 600 ohm network in ITU-R BS.468-4 Figure 1a.
  const f2 = frequencyHz ** 2;
  const real = 1 + f2 * (-1.363894795463638e-7 + f2 * (2.043828333606125e-15 - f2 * 4.737338981378384e-24));
  const imaginary = frequencyHz * (5.559488023498642e-4 + f2 * (-2.118150887518656e-11 + f2 * 1.306612257412824e-19));
  return frequencyHz / Math.hypot(real, imaginary);
}

const magnitudes = {
  a: aMagnitude, b: bMagnitude, c: cMagnitude, d: dMagnitude, k: kMagnitude, itu468: itu468Magnitude,
};

export function weightingOffsets(weighting: Exclude<FrequencyWeighting, 'z'>, sampleRate: number, fftSize: number) {
  const magnitude = magnitudes[weighting];
  const reference = weighting === 'k' ? 1 : magnitude(1000);
  const offsets = new Float64Array(fftSize / 2 + 1);
  const binHz = sampleRate / fftSize;
  offsets[0] = -Infinity;
  // Multiplying the PSD by the squared amplitude response adds 20 log10(|H|) in dB.
  for (let bin = 1; bin < offsets.length; ++bin) {
    offsets[bin] = 20 * Math.log10(magnitude(bin * binHz) / reference);
  }
  return offsets;
}
