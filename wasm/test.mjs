// Usage: node test.mjs pingz.wasm [file.gz ...]
// Decompresses each file, keeping points, then again from each point up to the next ones.

import assert from 'node:assert'
import { readFileSync } from 'node:fs'
import { gunzipSync, gzipSync } from 'node:zlib'

const [wasm, ...files] = process.argv.slice(2)
const { exports: pz } = new WebAssembly.Instance(new WebAssembly.Module(readFileSync(wasm)))
pz._initialize()
const view = (pointer, length) => new Uint8Array(pz.memory.buffer, pointer, length)
const WINDOW_SIZE = 32768

// Calls onData for each piece, until it returns false. Returns the last status.
function inflate(gz, point, step, onData) {
  const { window = new Uint8Array(), bits = -1 } = point
  let { next } = point
  view(pz.pz_window_buffer() + WINDOW_SIZE - window.length, window.length).set(window)
  assert.equal(pz.pz_start(bits, gz[next - 1] ?? 0, window.length), 0)
  while (next < gz.length) {
    const input = gz.subarray(next, next + step)
    view(pz.pz_input(), input.length).set(input)
    const length = pz.pz_inflate(input.length, step)
    if (length < 0) return length
    next += pz.pz_used()
    if (!onData(view(pz.pz_output(), length), next)) return 0
  }
  return 0
}

function check(name, gz, step = 65536, spacing = 0) {
  const expected = gunzipSync(gz)
  const points = []
  let at = 0
  const status = inflate(gz, { next: 0 }, step, (data, next) => {
    assert(data.every((byte, i) => byte === expected[at + i]), `${name}: wrong data near ${at}`)
    at += data.length
    if (pz.pz_bits() >= 0 && at >= (points.at(-1)?.at ?? -1) + spacing) {
      const window = view(pz.pz_window_buffer(), pz.pz_window()).slice()
      points.push({ at, next, bits: pz.pz_bits(), window })
    }
    return true
  })
  assert.equal(at, expected.length, name)
  for (const point of points) {
    let from = point.at
    const end = Math.min(from + 200_000, expected.length)
    inflate(gz, point, step, (data) => {
      assert(data.every((byte, i) => byte === expected[from + i]), `${name}: wrong data from point ${point.at}`)
      from += data.length
      return from < end
    })
    assert(from >= end, `${name}: too little data from point ${point.at}`)
  }
  console.log(`${name}: ${points.length} points`)
  return status
}

if (files.length) {
  for (const file of files) check(file, readFileSync(file), 65536, 1 << 20)
} else {
  let seed = 1
  const data = Uint8Array.from({ length: 400_000 }, (_, i) => {
    seed = (Math.imul(seed, 1103515245) + 12345) >>> 0
    return i % 90_000 < 20_000 ? seed >>> 24 : (seed >>> 28) + (i >> 12)
  })
  const gz = gzipSync(data)
  check('gzip', gz)
  check('small buffers', gzipSync(data.subarray(0, 60_000)), 7)
  check('stored', gzipSync(data, { level: 0 }))
  const members = Buffer.concat([gz, gzipSync(''), gz])
  assert.equal(check('members', members, 1000), 0)
  const inflateAll = (bytes) => inflate(bytes, { next: 0 }, 65536, () => true)
  assert.equal(inflateAll(Buffer.concat([gz, Buffer.from('other data')])), -1)
  const damaged = Buffer.from(gz)
  damaged[gz.length - 8] ^= 1 // in the checksum
  assert.equal(inflateAll(damaged), -1)
}
