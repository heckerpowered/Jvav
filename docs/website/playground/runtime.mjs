const encoder = new TextEncoder();
const math = Object.create(null);
for (const fn of ["cbrt", "hypot", "exp", "expm1", "log", "log2", "log10", "log1p", "sin", "cos", "tan", "asin", "acos", "atan", "atan2", "sinh", "cosh", "tanh", "asinh", "acosh", "atanh"]) {
    math[fn] = Math[fn];
}
math.exp2 = x => 2 ** x;
math.fmod = (x, y) => x % y;
// Jvav rounds halfway cases away from zero, including negative inputs.
math.round = x => x < 0 ? -Math.round(-x) : Math.round(x);

// Reducing by twice the divisor preserves the low bit of the quotient.
// Compare distances without halving a possibly subnormal divisor.
math.remainder = (value, divisor) => {
    const d = Math.abs(divisor);
    let r = Math.abs(value) % (2 * d);
    const odd = r >= d;
    if (odd) r -= d;
    if (r > d - r || (r === d - r && odd)) r -= d;
    return value < 0 || Object.is(value, -0) ? -r : r;
};

const word = new DataView(new ArrayBuffer(8));
function bits(value) {
    word.setFloat64(0, value);
    return word.getBigUint64(0);
}

math.nextafter = (value, toward) => {
    if (Number.isNaN(value) || Number.isNaN(toward)) return NaN;
    if (value === toward) return toward;
    if (value === 0) return Math.sign(toward) * Number.MIN_VALUE;
    const increasingMagnitude = (toward > value) === (value > 0);
    word.setBigUint64(0, bits(value) + (increasingMagnitude ? 1n : -1n));
    return word.getFloat64(0);
};

function decompose(value) {
    const raw = bits(Math.abs(value));
    const exponent = Number(raw >> 52n);
    const fraction = raw & ((1n << 52n) - 1n);
    const significand = exponent ? fraction | (1n << 52n) : fraction;
    return { significand: value < 0 ? -significand : significand, exponent: Math.max(1, exponent) - 1075 };
}

// JS multiplication rounds before the addition. Align the exact integer
// significands and round the sum once, including the subnormal range.
math.fma = (x, y, z) => {
    if (!Number.isFinite(x) || !Number.isFinite(y) || x === 0 || y === 0) return x * y + z;
    if (!Number.isFinite(z)) return z;
    if (z === 0) return x * y;
    const a = decompose(x), b = decompose(y), c = decompose(z);
    const productExponent = a.exponent + b.exponent;
    const exponent = Math.min(productExponent, c.exponent);
    const product = (a.significand * b.significand) << BigInt(productExponent - exponent);
    const sum = product + (c.significand << BigInt(c.exponent - exponent));
    if (!sum) return 0;
    const magnitude = sum < 0n ? -sum : sum;
    const shift = Math.max(0, magnitude.toString(2).length - 53, -1074 - exponent);
    let rounded = magnitude >> BigInt(shift);
    if (shift) {
        const dropped = magnitude - (rounded << BigInt(shift));
        const halfway = 1n << BigInt(shift - 1);
        if (dropped > halfway || (dropped === halfway && (rounded & 1n))) ++rounded;
    }
    return (sum < 0n ? -Number(rounded) : Number(rounded)) * 2 ** (exponent + shift);
};

/** Instantiate a Jvav module with std.io output. The host receives UTF-8 bytes,
 * including writes made by top-level statements during instantiation. */
export async function instantiate(bytes, write, imports = {}, { input = "", writeError = write } = {}) {
    let instance;
    const stdin = typeof input === "string" ? encoder.encode(input) : input;
    let cursor = 0;
    const range = (address, count) => {
        const exports = instance.exports;
        const memory = exports.memory instanceof WebAssembly.Memory ? exports.memory : exports.$memory;
        return new Uint8Array(memory.buffer, address >>> 0, Number(count));
    };
    const send = sink => (_, address, count) => sink(range(address, count).slice()) === false ? 0n : count;
    const env = Object.assign(Object.create(null), math, imports);
    env.jvav_read ??= (_, address, count) => {
        if (typeof stdin === "function") return BigInt(stdin(range(address, count)));
        const length = Math.min(Number(count), stdin.length - cursor);
        range(address, length).set(stdin.subarray(cursor, cursor + length));
        cursor += length;
        return BigInt(length);
    };
    env.jvav_write ??= send(write);
    env.jvav_write_error ??= send(writeError);
    env.jvav_monotonic_ns ??= () => BigInt(Math.floor(performance.now() * 1e6));
    env.jvav_unix_ms ??= () => BigInt(Date.now());
    let sleeper;
    env.jvav_wait_ns ??= delay => {
        if (delay === -1n) throw new Error("No runnable task or pending timer");
        const ms = Number(BigInt.asUintN(64, delay)) / 1e6;
        if (typeof SharedArrayBuffer !== "undefined") {
            sleeper ??= new Int32Array(new SharedArrayBuffer(4));
            Atomics.wait(sleeper, 0, 0, ms);
            return;
        }
        throw new Error("Blocking waits require a worker with shared memory");
    };
    const text = value => Number(write(encoder.encode(String(value))) !== false);
    env.jvav_write_byte = value => Number(write(Uint8Array.of(value)) !== false);
    env.jvav_write_i32 = text;
    env.jvav_write_u32 = value => text(value >>> 0);
    env.jvav_write_i64 = text;
    env.jvav_write_u64 = value => text(BigInt.asUintN(64, value));
    env.jvav_write_f64 = text;
    const module = bytes instanceof WebAssembly.Module ? bytes : await WebAssembly.compile(bytes);
    instance = await WebAssembly.instantiate(module, { env });
    return instance;
}

/** Run main, returning control to the host between batches of ready tasks
 * and while the freestanding scheduler is waiting for its next deadline. */
export async function runMain(instance) {
    const api = instance.exports;
    if (!api.$jvav_start) return api.main();
    const root = api.$jvav_start();
    let turns = 0;
    for (;;) {
        const delay = api.$jvav_poll(root);
        if (delay === -1n) return api.$jvav_result(root);
        if (delay === -2n) throw new Error("No runnable task or pending timer");
        if (delay === 0n && ++turns < 64) continue;
        turns = 0;
        const ms = Math.min(2147483647, Math.ceil(Number(BigInt.asUintN(64, delay)) / 1e6));
        await new Promise(resolve => setTimeout(resolve, ms));
    }
}
