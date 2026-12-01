import http from 'node:http';
import vm from 'node:vm';
import crypto from 'node:crypto';
import zlib from 'node:zlib';
import fs from 'node:fs';

const events = { inited: 'inited', request: 'request', updateAlert: 'updateAlert' };
const token = process.env.VIRELA_LX_TOKEN;
const requests = new Map();
const timers = new Map();
let nextId = 0;
let server;
let init;
let didInitialize = false;
let announced = false;
const initialized = new Promise(resolve => { init = resolve; });

function metadata(rawScript) {
    const info = { name: '', description: '', version: '', author: '', homepage: '', rawScript };
    const fields = /^\s*(?:\/\*+|\/\/|\*)\s*@(name|description|version|author|homepage)[ \t]+([^\r\n]*?)(?:\s*\*\/)?[ \t]*\r?$/gm;
    for (const [, key, value] of rawScript.matchAll(fields)) {
        if (!info[key]) info[key] = value.trim();
    }
    return info;
}

const bytes = value => value?.lxBytes ? Buffer.from(value.lxBytes) : value;
const success = value => JSON.stringify({ value });
const failure = error => JSON.stringify({ error: String(error?.message ?? error) });

class StartupError extends Error {
    constructor(code, message) {
        super(message);
        this.code = code;
    }
}

async function fetchResponse(url, options, controller) {
    const target = new URL(url);
    if (!['http:', 'https:'].includes(target.protocol)) throw new Error('Expected an HTTP(S) URL');
    const headers = new Headers(options.headers);
    let body = bytes(options.body);
    if (options.formData != null) {
        body = new FormData();
        const fields = Array.isArray(options.formData) ? options.formData : Object.entries(options.formData);
        const append = (name, field) => {
            if (Array.isArray(field)) {
                for (const value of field) append(name, value);
                return;
            }
            const value = bytes(field?.value ?? field?.buffer ?? field);
            if (Buffer.isBuffer(value)) {
                body.append(name, new Blob([value], { type: field?.options?.contentType ?? field?.content_type }),
                    field?.options?.filename ?? field?.filename ?? 'blob');
            } else {
                body.append(name, String(value));
            }
        };
        for (const [name, value] of fields) append(name, value);
    } else if (options.form != null) {
        body = new URLSearchParams(options.form);
    } else if (body != null && typeof body === 'object' && !Buffer.isBuffer(body)) {
        body = JSON.stringify(body);
        if (!headers.has('content-type')) headers.set('content-type', 'application/json');
    }

    const response = await fetch(target, { method: options.method || 'GET', headers, body, signal: controller.signal });
    const raw = Buffer.from(await response.arrayBuffer());
    const binary = options.encoding === null || ['buffer', 'arraybuffer'].includes(options.responseType);
    let responseBody = null;
    if (!binary) {
        responseBody = raw.toString(typeof options.encoding === 'string' ? options.encoding : 'utf8');
        try { responseBody = JSON.parse(responseBody); } catch { /* Text response. */ }
    }
    return { statusCode: response.status, statusMessage: response.statusText,
        headers: Object.fromEntries(response.headers), body: responseBody, raw: raw.toString('base64'),
        bytes: raw.length, binary };
}

const urlFields = ['href', 'origin', 'protocol', 'username', 'password', 'host', 'hostname', 'port',
    'pathname', 'search', 'hash'];

// Exchange serialized data with the context. Keep native functions, errors, promises and objects in the worker.
function dispatch(operation, json, complete) {
    try {
        const args = JSON.parse(json);
        switch (operation) {
        case 'inited':
            if (!didInitialize) {
                didInitialize = true;
                init(args[0]);
            }
            return success();
        case 'log':
            console.error(...args);
            return success();
        case 'request': {
            const [url, options] = args;
            const id = ++nextId;
            const controller = new AbortController();
            const timeout = setTimeout(() => controller.abort(), Number(options.timeout) > 0 ? options.timeout : 15000);
            requests.set(id, controller);
            const finish = result => {
                clearTimeout(timeout);
                requests.delete(id);
                complete(result);
            };
            fetchResponse(url, options, controller).then(result => finish(success(result)), error => finish(failure(error)));
            return success(id);
        }
        case 'cancel':
            requests.get(args[0])?.abort();
            return success();
        case 'timer': {
            const [repeat, delay] = args;
            const id = ++nextId;
            const call = () => {
                if (!repeat) timers.delete(id);
                complete();
            };
            timers.set(id, (repeat ? setInterval : setTimeout)(call, delay));
            return success(id);
        }
        case 'clearTimer':
            clearTimeout(timers.get(args[0]));
            timers.delete(args[0]);
            return success();
        case 'url': {
            const [input, base, field, value] = args;
            const url = new URL(input, base ?? undefined);
            if (field) url[field] = value;
            return success(Object.fromEntries(urlFields.map(key => [key, url[key]])));
        }
        case 'params': return success([...new URLSearchParams(args[0])]);
        case 'paramsString': return success(new URLSearchParams(args[0]).toString());
        case 'bufferFrom': return success([...Buffer.from(args[0], args[1] ?? undefined)]);
        case 'bufferString': return success(Buffer.from(args[0]).toString(args[1] ?? undefined));
        case 'decode': return success(new TextDecoder(args[1], args[2]).decode(Uint8Array.from(args[0])));
        case 'atob': return success(atob(args[0]));
        case 'btoa': return success(btoa(args[0]));
        case 'md5': return success(crypto.createHash('md5').update(args[0]).digest('hex'));
        case 'randomBytes': return success([...crypto.randomBytes(args[0])]);
        case 'aes': {
            const [data, mode, key, iv] = args;
            const cipher = crypto.createCipheriv(mode, bytes(key), bytes(iv));
            return success([...Buffer.concat([cipher.update(bytes(data)), cipher.final()])]);
        }
        case 'rsa': {
            const [data, key] = args;
            const publicKey = crypto.createPublicKey(bytes(key));
            const input = Buffer.from(bytes(data));
            const keyBytes = Math.ceil(publicKey.asymmetricKeyDetails.modulusLength / 8);
            const padded = Buffer.alloc(keyBytes);
            input.copy(padded, keyBytes - input.length);
            const encrypted = crypto.publicEncrypt({ key: publicKey, padding: crypto.constants.RSA_NO_PADDING }, padded);
            return success([...encrypted]);
        }
        case 'inflate':
        case 'deflate':
            zlib[operation](bytes(args[0]), (error, result) => complete(error ? failure(error) : success([...result])));
            return success();
        default: throw new Error('Unknown LX operation');
        }
    } catch (error) {
        return failure(error);
    }
}

// This function is compiled in the VM realm. Its host dispatcher is private to the API closures.
function installApi(host, scriptJson, eventsJson) {
    'use strict';

    const parse = JSON.parse;
    const stringify = JSON.stringify;
    const eventNames = Object.freeze(parse(eventsJson));
    const pack = (key, value) => {
        if (ArrayBuffer.isView(value)) {
            value = new Uint8Array(value.buffer, value.byteOffset, value.byteLength);
        } else if (value instanceof ArrayBuffer) {
            value = new Uint8Array(value);
        }
        return value instanceof Uint8Array ? { lxBytes: Array.from(value) } : value;
    };
    function unpack(json) {
        const result = parse(json);
        if (result.error !== undefined) throw new Error(result.error);
        return result.value;
    }
    const call = (op, args, done) => unpack(host(op, stringify(args, pack), done));

    class Buffer extends Uint8Array {
        static from(data, encodingOrOffset, length) {
            if (typeof data === 'string') return new Buffer(call('bufferFrom', [data, encodingOrOffset]));
            if (data instanceof ArrayBuffer || data instanceof SharedArrayBuffer) {
                return new Buffer(data, encodingOrOffset, length);
            }
            if (typeof data === 'number') throw new TypeError('Invalid buffer input');
            return new Buffer(data?.type === 'Buffer' ? data.data : data);
        }
        static isBuffer(data) { return data instanceof Buffer; }
        static byteLength(data, encoding) {
            return typeof data === 'string' ? Buffer.from(data, encoding).length : data.byteLength;
        }
        static alloc(size, fill = 0, encoding) {
            const buffer = new Buffer(size);
            if (typeof fill !== 'string') return buffer.fill(fill);
            const pattern = Buffer.from(fill, encoding);
            for (let offset = 0; pattern.length && offset < size; offset += pattern.length) {
                buffer.set(pattern.subarray(0, size - offset), offset);
            }
            return buffer;
        }
        static concat(list, length = list.reduce((total, part) => total + part.length, 0)) {
            const result = new Buffer(length);
            let offset = 0;
            for (const part of list) {
                result.set(part.subarray(0, length - offset), offset);
                offset = Math.min(length, offset + part.length);
            }
            return result;
        }
        toString(encoding = 'utf8', start = 0, end = this.length) {
            return call('bufferString', [Array.from(this.subarray(Math.max(0, start), Math.max(0, end))), encoding]);
        }
        slice(start, end) { return this.subarray(start, end); }
    }

    class URLSearchParams {
        #entries;
        constructor(value = '') {
            const input = typeof value !== 'string' && value?.[Symbol.iterator] ? Array.from(value) : value;
            this.#entries = call('params', [input]);
        }
        get size() { return this.#entries.length; }
        append(name, value) { this.#entries.push([String(name), String(value)]); }
        delete(name, value) {
            this.#entries = this.#entries.filter(([key, item]) => key !== String(name)
                || (value !== undefined && item !== String(value)));
        }
        get(name) { return this.#entries.find(([key]) => key === String(name))?.[1] ?? null; }
        getAll(name) { return this.#entries.filter(([key]) => key === String(name)).map(([, value]) => value); }
        has(name, value) { return this.#entries.some(([key, item]) => key === String(name)
            && (value === undefined || item === String(value))); }
        set(name, value) {
            name = String(name);
            const first = this.#entries.findIndex(([key]) => key === name);
            if (first < 0) this.append(name, value);
            else {
                this.#entries[first] = [name, String(value)];
                this.#entries = this.#entries.filter(([key], index) => key !== name || index === first);
            }
        }
        sort() { this.#entries.sort(([a], [b]) => a < b ? -1 : a > b ? 1 : 0); }
        *entries() { for (const entry of this.#entries) yield [...entry]; }
        *keys() { for (const [name] of this.#entries) yield name; }
        *values() { for (const [, value] of this.#entries) yield value; }
        forEach(fn, thisArg) { for (const [name, value] of this) fn.call(thisArg, value, name, this); }
        [Symbol.iterator]() { return this.entries(); }
        toString() { return call('paramsString', [this.#entries]); }
    }

    class URL {
        #parts;
        #params;
        #query;
        constructor(input, base) { this.#set(call('url', [String(input), base === undefined ? null : String(base)])); }
        #set(parts) {
            this.#parts = parts;
            this.#params = new URLSearchParams(parts.search);
            this.#query = this.#params.toString();
        }
        get searchParams() { return this.#params; }
        get href() {
            const query = this.#params.toString();
            return query === this.#query ? this.#parts.href : call('url', [this.#parts.href, null, 'search', query]).href;
        }
        set href(value) { this.#set(call('url', [String(value)])); }
        toString() { return this.href; }
        toJSON() { return this.href; }
        static canParse(input, base) {
            try { new URL(input, base); return true; } catch { return false; }
        }
        static {
            for (const field of ['origin', 'protocol', 'username', 'password', 'host', 'hostname', 'port',
                'pathname', 'search', 'hash']) {
                Object.defineProperty(this.prototype, field, {
                    get() { return field === 'search' ? call('url', [this.href]).search : this.#parts[field]; },
                    set: field === 'origin' ? undefined : function (value) {
                        this.#set(call('url', [this.href, null, field, String(value)]));
                    },
                });
            }
        }
    }

    class TextEncoder {
        get encoding() { return 'utf-8'; }
        encode(value = '') { return Uint8Array.from(Buffer.from(String(value))); }
        encodeInto(value, destination) {
            let read = 0;
            let written = 0;
            for (const char of String(value)) {
                const bytes = this.encode(char);
                if (written + bytes.length > destination.length) break;
                destination.set(bytes, written);
                read += char.length;
                written += bytes.length;
            }
            return { read, written };
        }
    }
    class TextDecoder {
        constructor(label = 'utf-8', { fatal = false, ignoreBOM = false } = {}) {
            this.encoding = String(label);
            this.fatal = !!fatal;
            this.ignoreBOM = !!ignoreBOM;
        }
        decode(value = []) {
            const buffer = ArrayBuffer.isView(value) ? new Uint8Array(value.buffer, value.byteOffset, value.byteLength) : value;
            return call('decode', [Array.from(new Uint8Array(buffer)), this.encoding,
                { fatal: this.fatal, ignoreBOM: this.ignoreBOM }]);
        }
    }

    const timer = (repeat, handler, delay, ...args) => call('timer', [repeat, Number(delay) || 0], () => handler(...args));
    const clearTimer = id => call('clearTimer', [id]);
    const logger = (...args) => call('log', args.map(arg => {
        try { return typeof arg === 'string' ? arg : stringify(arg) ?? String(arg); }
        catch { return String(arg); }
    }));
    let handler;
    function request(url, options, callback) {
        if (typeof options === 'function') [options, callback] = [{}, options];
        options = { ...options };
        if (options.body instanceof URLSearchParams) {
            options.form = [...options.body];
            delete options.body;
        }
        if (options.form instanceof URLSearchParams) options.form = [...options.form];
        const start = done => call('request', [String(url), options], result => {
            let response;
            try {
                response = unpack(result);
                const encoded = response.raw;
                let raw;
                Object.defineProperty(response, 'raw', {
                    get: () => raw ??= Buffer.from(encoded, 'base64'),
                });
                if (response.binary) response.body = response.raw;
                delete response.binary;
            } catch (error) {
                done(error, null, null);
                return;
            }
            done(null, response, response.body);
        });
        if (typeof callback === 'function') {
            let id;
            try { id = start(callback); }
            catch (error) { Promise.resolve().then(() => callback(error, null, null)); }
            return () => call('cancel', [id]);
        }
        return new Promise((resolve, reject) => start((error, response) => error ? reject(error) : resolve(response)));
    }
    const zip = (op, data) => new Promise((resolve, reject) => {
        call(op, [Buffer.from(data)], result => {
            try { resolve(Buffer.from(unpack(result))); } catch (error) { reject(error); }
        });
    });
    const lx = {
        EVENT_NAMES: eventNames, version: '2.0.0', env: 'desktop', currentScriptInfo: parse(scriptJson),
        async on(event, listener) {
            if (event !== eventNames.request || typeof listener !== 'function') throw new Error('Invalid LX event registration');
            handler = listener;
        },
        async send(event, data) {
            if (event === eventNames.inited) call('inited', [data ?? {}]);
            else if (event === eventNames.updateAlert) logger(data?.log ?? '');
            else throw new Error('Unsupported LX event');
        },
        request,
        utils: {
            buffer: { from: Buffer.from, bufToString: (data, format) => Buffer.from(data, 'binary').toString(format) },
            crypto: {
                aesEncrypt: (data, mode, key, iv) => Buffer.from(call('aes', [data, mode, key, iv])),
                rsaEncrypt: (data, key) => Buffer.from(call('rsa', [data, key])),
                randomBytes: size => Buffer.from(call('randomBytes', [size])),
                md5: str => call('md5', [String(str)]),
            },
            zlib: { inflate: data => zip('inflate', data), deflate: data => zip('deflate', data) },
        },
    };
    Object.assign(globalThis, {
        window: globalThis, self: globalThis, lx, URL, URLSearchParams, TextEncoder, TextDecoder, Buffer,
        setTimeout: (fn, delay, ...args) => timer(false, fn, delay, ...args),
        setInterval: (fn, delay, ...args) => timer(true, fn, delay, ...args),
        clearTimeout: clearTimer, clearInterval: clearTimer,
        atob: value => call('atob', [String(value)]), btoa: value => call('btoa', [String(value)]),
        console: { log: logger, info: logger, warn: logger, error: logger, debug: logger },
    });

    return {
        hasHandler: () => !!handler,
        async resolve(json, complete) {
            try {
                const result = await handler(parse(json));
                complete(stringify({ url: typeof result === 'string' ? result : result?.url }));
            } catch (error) {
                complete(stringify({ error: String(error?.message ?? error) }));
            }
        },
    };
}

function respond(res, status, data) {
    res.writeHead(status, { 'Content-Type': 'application/json; charset=utf-8' });
    res.end(JSON.stringify(data));
}

async function resolve(req, res, api) {
    let payload;
    try {
        let body = '';
        req.setEncoding('utf8');
        for await (const chunk of req) {
            body += chunk;
            if (body.length > 65536) return respond(res, 413, { code: 1, error: 'Request too large' });
        }
        payload = JSON.parse(body);
        if (!payload || typeof payload.songId !== 'string' || !payload.songId || typeof payload.source !== 'string'
            || typeof payload.quality !== 'string') throw new Error('Invalid resolve payload');
    } catch {
        return respond(res, 400, { code: 1, error: 'Invalid resolve payload' });
    }
    const { source, songId, quality, title = '', artist = '', album = '', durationMs = 0 } = payload;
    const musicInfo = { songmid: songId, id: songId, hash: songId, name: title, singer: artist, albumName: album,
        interval: durationMs > 0 ? Math.round(durationMs / 1000) : 0, source,
        meta: { songId, albumName: album, qualitys: [] } };
    const input = JSON.stringify({ source, action: 'musicUrl', info: { type: quality, musicInfo } });
    const result = await new Promise(done => { api.resolve(input, done); });
    const { url, error } = JSON.parse(result);
    if (typeof url === 'string') {
        try {
            const parsed = new URL(url);
            if (['http:', 'https:'].includes(parsed.protocol)) return respond(res, 200, { code: 0, url: url.trim(), quality });
        } catch { /* Invalid stream URL. */ }
    }
    return respond(res, 404, { code: 1, error: error || 'LX script returned no playable stream URL' });
}

function shutdown() {
    server?.close();
    server?.closeAllConnections?.();
    for (const request of requests.values()) request.abort();
    for (const timer of timers.values()) clearTimeout(timer);
    process.exit(0);
}

function reportFailure(error) {
    const message = String(error?.message ?? error);
    if (announced) {
        console.error(message);
        process.exit(1);
    }
    announced = true;
    const code = error instanceof StartupError ? error.code : undefined;
    process.stdout.write('VIRELA_LX_ERROR ' + JSON.stringify({ code, error: message }) + '\n', () => process.exit(1));
}

process.stdin.on('end', shutdown);
process.stdin.on('close', shutdown);
process.stdin.resume();
process.on('SIGINT', shutdown);
process.on('SIGTERM', shutdown);
process.on('uncaughtException', reportFailure);
process.on('unhandledRejection', reportFailure);

try {
    if (Number(process.versions.node.split('.')[0]) < 18) {
        throw new StartupError('node-version', 'Node.js 18 or later is required');
    }
    if (!token) throw new StartupError('missing-token', 'Missing Virela worker token');
    const path = process.argv[2];
    const rawScript = fs.readFileSync(path, 'utf8');
    const info = metadata(rawScript);
    const context = vm.createContext(Object.create(null), { codeGeneration: { strings: false, wasm: false } });
    const bootstrap = vm.compileFunction('"use strict"; return (' + installApi.toString() + ')(host, info, events);',
        ['host', 'info', 'events'], { parsingContext: context });
    const api = bootstrap(dispatch, JSON.stringify(info), JSON.stringify(events));
    const denyImports = vm.compileFunction('"use strict"; throw new Error("Modules are unavailable in LX scripts");',
        [], { parsingContext: context });
    new vm.Script(rawScript, { filename: path, importModuleDynamically: denyImports })
        .runInContext(context, { timeout: 2000 });
    let wait;
    const status = await Promise.race([initialized, new Promise(resolve => { wait = setTimeout(resolve, 4000); })]);
    clearTimeout(wait);
    if (!status) throw new StartupError('not-initialized', 'LX script did not announce initialization');
    if (status.status === false) throw new StartupError('init-rejected', status.message || '');
    if (!api.hasHandler()) throw new StartupError('no-handler', 'LX script did not register a request handler');
    const { sources = {}, message = '' } = status;

    server = http.createServer((req, res) => {
        if (req.headers['x-virela-token'] !== token) return respond(res, 401, { code: 1, error: 'Unauthorized' });
        if (req.method === 'GET' && req.url === '/health') {
            const { name, version, author } = info;
            return respond(res, 200, { ok: true, name, version, author, sources });
        }
        if (req.method === 'POST' && req.url === '/resolve') {
            return resolve(req, res, api).catch(error => respond(res, 500, { code: 1, error: error.message }));
        }
        return respond(res, 404, { code: 1, error: 'Not found' });
    });
    await new Promise((resolve, reject) => {
        server.once('error', reject);
        server.listen(0, '127.0.0.1', resolve);
    });
    const ready = JSON.stringify({ port: server.address().port, sources, message });
    announced = true;
    console.log('VIRELA_LX_READY ' + ready);
} catch (error) {
    reportFailure(error);
}
