#!/usr/bin/env node
// SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
// Reference renders from the ORIGINAL normalbyproxy synth, for the accuracy
// test in tests/sh101_ref_test.c.
//
//   node tools/ref_render.mjs <normalbyproxy repo> <output dir>
//
// Loads src/audio/synth/sh101.worklet.ts and the patch curves from SH101.ts
// (defaultPatch, physicalPatch) straight from the app's source, without
// modifying them: Node strips the TypeScript types, the Braids import is
// stubbed (this firmware has no Braids), and a fake AudioWorkletGlobalScope
// drives process() in 128-sample blocks at 44.1 kHz. Writes, per scenario,
// <name>.f32 (mono float32 voice output) plus scenarios.txt, the exact patch
// values (already quantized to the firmware's 0..127 steps) and note events
// the C test replays.
import { readFileSync, writeFileSync, mkdirSync } from 'node:fs'
import { join } from 'node:path'
import { stripTypeScriptTypes } from 'node:module'

const [repo, out] = process.argv.slice(2)
if (!repo || !out) {
  console.error('usage: ref_render.mjs <normalbyproxy repo> <output dir>')
  process.exit(2)
}
const SR = 44100
const BLOCK = 128
const synthDir = join(repo, 'src/audio/synth')

async function loadModule(source) {
  const js = stripTypeScriptTypes(source, { mode: 'strip' })
  return import('data:text/javascript;base64,' + Buffer.from(js).toString('base64'))
}

// ---- SH101.ts: the curve functions only (its imports need Vite). ----------
const sh101 = readFileSync(join(synthDir, 'SH101.ts'), 'utf8')
const from = sh101.indexOf('export function defaultPatch')
const to = sh101.indexOf('// Lookahead scheduling')
if (from < 0 || to < 0) throw new Error('SH101.ts layout changed')
const curves = await loadModule('const MODEL_COUNT = 1\n' + sh101.slice(from, to))

// ---- sh101.worklet.ts in a fake AudioWorkletGlobalScope. -------------------
let worklet = readFileSync(join(synthDir, 'sh101.worklet.ts'), 'utf8')
worklet = worklet
  .replace(/^import \{ BraidsVoice \}.*$/m, '')
  .replace(/^import \{ SH101_PROCESSOR_NAME.*$/m, "const SH101_PROCESSOR_NAME = 'sh101'")
const scope = `
const g = globalThis
const sampleRate = ${SR}
let currentTime = 0
g.__setTime = (t) => { currentTime = t }
class AudioWorkletProcessor { constructor() { this.port = { onmessage: null } } }
class BraidsVoice { constructor() { this.note = 60; this.timbre = 0; this.color = 0 }
  setModel() {} strike() {} next() { return 0 } }
function registerProcessor(name, ctor) { g.__processor = ctor }
`
await loadModule(scope + worklet)
const Processor = globalThis.__processor
if (!Processor) throw new Error('worklet did not register')

// ---- Scenarios -------------------------------------------------------------
// Values are panel units, as SH101Patch. Continuous ones are quantized to
// the firmware's 0..127 steps so both sides play the same patch.
const CONTINUOUS = new Set(['volume', 'portamento', 'lfoRate', 'vcoMod', 'pw', 'mixPulse', 'mixSaw', 'mixSub',
  'mixNoise', 'cutoff', 'res', 'envMod', 'vcfMod', 'kyb', 'attack', 'decay', 'sustain', 'release'])
const q = (v) => Math.round(v * 127) / 127
const ms = (t) => Math.round((t * SR) / BLOCK) * BLOCK // events on block edges

const scenarios = [
  { name: 'init', seconds: 1.6, patch: { mixNoise: 0 },
    events: [[0.3, 'on', 36], [1.0, 'off', 36]] },
  { name: 'pluck', seconds: 2.0,
    patch: { mixNoise: 0, cutoff: 0.45, res: 0.6, envMod: 0.55, attack: 0, decay: 0.45, sustain: 0.15, release: 0.3 },
    events: [[0.3, 'on', 36], [0.7, 'off', 36], [0.9, 'on', 48], [1.3, 'off', 48]] },
  { name: 'scream', seconds: 1.6,
    patch: { mixNoise: 0, mixSaw: 0, cutoff: 0.55, res: 1, envMod: 0, attack: 0, sustain: 1 },
    events: [[0.3, 'on', 48], [1.3, 'off', 48]] },
  { name: 'pwm_sub', seconds: 1.6,
    patch: { mixNoise: 0, mixSaw: 0, mixPulse: 1, mixSub: 0.7, subType: 2, range: 1, pw: 0.8, pwmMode: 0,
      lfoRate: 0.35, cutoff: 0.8, res: 0.2 },
    events: [[0.3, 'on', 40], [1.3, 'off', 40]] },
  { name: 'glide', seconds: 1.8,
    patch: { mixNoise: 0, portaMode: 2, portamento: 0.5, cutoff: 0.6, res: 0.3, kyb: 1 },
    events: [[0.3, 'on', 36], [0.6, 'on', 48], [0.9, 'off', 36], [1.1, 'on', 41], [1.2, 'off', 48], [1.5, 'off', 41]] },
  { name: 'lfo_mod', seconds: 1.8,
    patch: { mixNoise: 0, lfoWave: 2, lfoRate: 0.5, vcoMod: 0.4, vcfMod: 0.6, cutoff: 0.5, res: 0.5, lfoTrig: true },
    events: [[0.3, 'on', 43], [1.5, 'off', 43]] },
  { name: 'lfo_trig_env', seconds: 1.8,
    patch: { mixNoise: 0, envTrig: 2, lfoWave: 1, lfoRate: 0.55, lfoTrig: true, attack: 0, decay: 0.3, sustain: 0,
      cutoff: 0.4, envMod: 0.6, res: 0.4 },
    events: [[0.3, 'on', 36], [1.5, 'off', 36]] },
  { name: 'gate_vca', seconds: 1.4,
    patch: { mixNoise: 0, mixSaw: 0, mixPulse: 1, pwmMode: 1, pw: 0.5, vcaMode: 1, cutoff: 0.7, envMod: 0.3, decay: 0.3, sustain: 0 },
    events: [[0.3, 'on', 45], [0.8, 'off', 45]] },
  { name: 'noise', seconds: 1.4,
    patch: { mixSaw: 0, mixNoise: 1, cutoff: 0.75, res: 0.3 },
    events: [[0.3, 'on', 60], [1.0, 'off', 60]] },
]

mkdirSync(out, { recursive: true })
let spec = ''
for (const sc of scenarios) {
  const ui = { ...curves.defaultPatch(), ...sc.patch }
  for (const k of Object.keys(ui)) if (CONTINUOUS.has(k)) ui[k] = q(ui[k])
  const proc = new Processor()
  const post = (data) => proc.port.onmessage({ data })
  globalThis.__setTime(0)
  post({ t: 'patch', p: curves.physicalPatch(ui) })
  const n = Math.round(sc.seconds * SR / BLOCK) * BLOCK
  const buf = new Float32Array(n)
  const events = sc.events.map(([t, kind, note]) => ({ at: ms(t), kind, note }))
  for (const ev of events) post({ t: ev.kind, n: ev.note, time: ev.at / SR })
  for (let at = 0; at < n; at += BLOCK) {
    globalThis.__setTime(at / SR)
    const ch0 = new Float32Array(BLOCK)
    proc.process([], [[ch0]])
    buf.set(ch0, at)
  }
  writeFileSync(join(out, sc.name + '.f32'), Buffer.from(buf.buffer))
  spec += `scenario ${sc.name} ${n}\n`
  for (const [k, val] of Object.entries(ui)) spec += `p ${k} ${typeof val === 'boolean' ? (val ? 1 : 0) : val}\n`
  for (const ev of events) spec += `e ${ev.at} ${ev.kind} ${ev.note}\n`
  spec += 'end\n'
}
writeFileSync(join(out, 'scenarios.txt'), spec)
console.log(`reference: ${scenarios.length} scenarios from ${synthDir} -> ${out}`)
