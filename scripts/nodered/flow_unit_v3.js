#!/usr/bin/env node
/*
 * flow_unit_v3.js - local unit harness for envelope-v3.json
 *
 * Verifies the v3 gateway semantics without a Node-RED instance:
 *   - graph consistency (wires, 5 HTTP endpoints, one response)
 *   - /relay validation, offline 503, busy 429
 *   - hello registers session, replaces session, fails old pending
 *   - hb refreshes last_seen and restores online
 *   - result correlated by id, busy/timeout HTTP mapping, duplicates logged
 *   - sweep: pending timeout 504, stale device offline
 *   - /devices omits session, /health counters
 *   - matched results -> debug event + history + GET /results
 *
 * Usage: node scripts/nodered/flow_unit_v3.js   (exit 0 = all PASS)
 */
'use strict';

const fs = require('fs');
const path = require('path');

const flowPath = path.join(__dirname, 'envelope-v3.json');
const nodes = JSON.parse(fs.readFileSync(flowPath, 'utf8'));

const byId = {};
const funcs = {};
for (const n of nodes) {
    byId[n.id] = n;
    if (n.type === 'function') {
        funcs[n.name] = n.func;
    }
}

let failures = 0;
function check(name, cond, extra) {
    if (cond) {
        console.log('PASS ' + name + (extra ? ' | ' + extra : ''));
    } else {
        failures++;
        console.log('FAIL ' + name + (extra ? ' | ' + extra : ''));
    }
}

function makeFlow() {
    const store = {};
    return {
        get(k) { return store[k]; },
        set(k, v) { store[k] = v; },
        store,
    };
}

function makeNode() {
    const calls = [];
    return {
        warn(...a) { calls.push(['warn', ...a]); },
        status(s) { calls.push(['status', s]); },
        log() {}, error() {}, send() {},
        calls,
    };
}

function run(name, msg, flow, node) {
    const fn = new Function('msg', 'flow', 'node', funcs[name]);
    return fn(msg, flow, node);
}

function hello(flow, session, id) {
    const out = run('ws-gateway', {
        payload: JSON.stringify({
            v: 3, type: 'hello', device_id: id || 'esp32-abc123',
            fw: 'esp32-postman/0.3.0', ip: '192.168.1.5',
        }),
        _session: { type: 'websocket', id: session },
    }, flow, makeNode());
    return out;
}

/* ---- graph self-consistency ---- */
{
    let dangling = 0, httpIn = 0, httpResp = 0;
    for (const n of nodes) {
        if (n.type === 'http in') { httpIn++; }
        if (n.type === 'http response') { httpResp++; }
        for (const outs of (n.wires || [])) {
            for (const id of outs) {
                if (!byId[id]) { dangling++; console.log('  dangling wire -> ' + id); }
            }
        }
    }
    check('all wire targets exist', dangling === 0, dangling + ' dangling');
    check('four HTTP endpoints', httpIn === 4, httpIn + ' http in');
    check('single http response', httpResp === 1);
    check('v3 listener path',
        !!byId.f3a0000000000002
        && byId.f3a0000000000002.type === 'websocket-listener'
        && byId.f3a0000000000002.path === 'envelope/v3');
    check('ws in + ws out present', !!byId.f3a0000000000006 && !!byId.f3a0000000000007);
}

/* ---- function bodies compile ---- */
{
    let bad = 0;
    for (const name of Object.keys(funcs)) {
        try {
            new Function('msg', 'flow', 'node', funcs[name]); // eslint-disable-line no-new-func
        } catch (e) {
            bad++;
            console.log('  compile fail ' + name + ': ' + e.message);
        }
    }
    check('all function nodes compile', bad === 0, bad + ' bad');
}

/* ---- 1. /relay validation ---- */
{
    const flow = makeFlow();
    const badBody = run('relay-validate', { payload: { http: {} } }, flow, makeNode());
    check('relay without device_id -> 400',
        badBody && !badBody[0] && badBody[1] && badBody[1].statusCode === 400
        && badBody[1].payload.error === 'bad_request');

    const noHttp = run('relay-validate',
        { payload: { device_id: 'esp32-abc123' } }, flow, makeNode());
    check('relay without http -> 400',
        noHttp && !noHttp[0] && noHttp[1] && noHttp[1].statusCode === 400);
}

/* ---- 2. offline -> 503, nothing pending ---- */
{
    const flow = makeFlow();
    const v = run('relay-validate', {
        payload: { device_id: 'esp32-abc123', http: { method: 'POST', url: 'http://192.168.1.9/echo' } },
    }, flow, makeNode());
    const out = run('gateway-send', v[0], flow, makeNode());
    check('offline device -> 503 device_offline',
        out && !out[0] && out[1] && out[1].statusCode === 503
        && out[1].payload.error === 'device_offline');
    check('offline -> no pending', !flow.store.pending);
}

/* ---- 3. hello registers device; /devices hides session ---- */
{
    const flow = makeFlow();
    const out = hello(flow, 'sess-1');
    const rec = flow.store.devices && flow.store.devices['esp32-abc123'];
    check('hello -> registry online',
        !!rec && rec.session === 'sess-1' && rec.status === 'online'
        && rec.fw === 'esp32-postman/0.3.0' && rec.ip === '192.168.1.5');
    check('hello -> log event only', out && out[0] && out[0].payload.topic === 'hello' && !out[1]);

    const devMsg = run('devices-list', {}, flow, makeNode());
    check('/devices returns list without session',
        devMsg.statusCode === 200 && devMsg.payload.devices.length === 1
        && devMsg.payload.devices[0].device_id === 'esp32-abc123'
        && devMsg.payload.devices[0].session === undefined,
        JSON.stringify(devMsg.payload.devices[0]));
}

/* ---- 4. online relay -> v3 task frame + pending ---- */
{
    const flow = makeFlow();
    hello(flow, 'sess-1');
    const v = run('relay-validate', {
        payload: {
            device_id: 'esp32-abc123',
            http: {
                method: 'post', url: 'http://192.168.1.9/echo',
                headers: { 'Content-Type': 'application/json' },
                body: { x: 1 }, timeout_ms: 5000,
            },
        },
    }, flow, makeNode());
    const out = run('gateway-send', v[0], flow, makeNode());
    check('online -> ws msg targeted to session',
        out && out[0] && out[0]._session && out[0]._session.id === 'sess-1');
    const frame = out && out[0] && JSON.parse(out[0].payload);
    check('online -> v3 task frame',
        !!frame && frame.v === 3 && frame.type === 'task'
        && /^req-/.test(frame.id) && frame.http.method === 'POST'
        && frame.http.url === 'http://192.168.1.9/echo'
        && frame.http.body === '{"x":1}' && frame.http.timeout_ms === 5000,
        frame && JSON.stringify(frame).slice(0, 160));
    const p = flow.store.pending && flow.store.pending[frame.id];
    check('online -> pending registered',
        !!p && p.device_id === 'esp32-abc123' && !!p.msg
        && p.due_at > Date.now() + 5000);

    const v2 = run('relay-validate', {
        payload: { device_id: 'esp32-abc123', http: { method: 'GET', url: 'http://192.168.1.9/echo' } },
    }, flow, makeNode());
    const busy = run('gateway-send', v2[0], flow, makeNode());
    check('in-flight device -> 429 device_busy',
        busy && !busy[0] && busy[1] && busy[1].statusCode === 429
        && busy[1].payload.error === 'device_busy');
    check('busy -> only one pending', Object.keys(flow.store.pending).length === 1);
}

/* ---- 5. hello on a new session fails old pending ---- */
{
    const flow = makeFlow();
    flow.set('devices', { 'esp32-abc123': { session: 'sess-1', status: 'online', last_seen: Date.now() } });
    flow.set('pending', {
        req_old: { device_id: 'esp32-abc123', msg: { res: 'OLD' }, due_at: Date.now() + 99999 },
    });
    const out = hello(flow, 'sess-2');
    const replies = out && out[1];
    check('new session -> old pending replied 502 device_reconnected',
        Array.isArray(replies) && replies.length === 1
        && replies[0].statusCode === 502
        && replies[0].payload.error === 'device_reconnected'
        && replies[0].res === 'OLD');
    check('new session -> pending cleared', !flow.store.pending.req_old);
    check('new session -> registry replaced',
        flow.store.devices['esp32-abc123'].session === 'sess-2');
}

/* ---- 6. hb refreshes and restores online ---- */
{
    const flow = makeFlow();
    flow.set('devices', {
        'esp32-abc123': { session: 'sess-1', status: 'offline', last_seen: 1 },
    });
    const out = run('ws-gateway', {
        payload: JSON.stringify({
            v: 3, type: 'hb', device_id: 'esp32-abc123',
            rssi: -45, heap_free: 123456, uptime_s: 99,
        }),
    }, flow, makeNode());
    const rec = flow.store.devices['esp32-abc123'];
    check('hb -> online + last_seen + telemetry',
        rec.status === 'online' && rec.last_seen > 1
        && rec.rssi === -45 && rec.heap_free === 123456 && rec.uptime_s === 99);
    check('hb -> log event only', out && out[0] && out[0].payload.topic === 'hb' && !out[1]);
}

/* ---- 7. result success correlates by id ---- */
{
    const flow = makeFlow();
    flow.set('pending', {
        'req_done': { device_id: 'esp32-abc123', msg: { res: 'RES' }, due_at: Date.now() + 99999 },
    });
    const out = run('ws-gateway', {
        payload: JSON.stringify({
            v: 3, type: 'result', id: 'req_done', status: 200,
            headers: ['Content-Type: application/json'],
            body: '{"Code":"0","Msg":"ok"}', truncated: false,
        }),
    }, flow, makeNode());
    const r = out && out[1] && out[1][0];
    check('result success -> 200 ok body parsed',
        !!r && r.statusCode === 200 && r.payload.ok === true
        && r.payload.body.Code === '0' && r.payload.truncated === false
        && r.payload.headers.length === 1 && r.res === 'RES',
        r && JSON.stringify(r.payload).slice(0, 160));
    check('result success -> pending removed', !flow.store.pending.req_done);
}

/* ---- 8. result failures map to HTTP codes ---- */
{
    for (const [err, code] of [['busy', 429], ['timeout', 504], ['connect', 502], ['too_large', 413]]) {
        const flow = makeFlow();
        flow.set('pending', {
            req_fail: { device_id: 'd', msg: { res: 'R' }, due_at: Date.now() + 99999 },
        });
        const out = run('ws-gateway', {
            payload: JSON.stringify({ v: 3, type: 'result', id: 'req_fail', status: 0, error: err }),
        }, flow, makeNode());
        const r = out && out[1] && out[1][0];
        check('result ' + err + ' -> ' + code,
            !!r && r.statusCode === code && r.payload.ok === false && r.payload.error === err);
        check('result ' + err + ' -> pending removed', !flow.store.pending.req_fail);
    }
}

/* ---- 9. duplicate/unknown result only logged ---- */
{
    const flow = makeFlow();
    const out = run('ws-gateway', {
        payload: JSON.stringify({ v: 3, type: 'result', id: 'ghost', status: 200, body: 'x' }),
    }, flow, makeNode());
    check('unknown result -> log only',
        out && out[0] && out[0].payload.topic === 'up:result_unmatched' && !out[1]);

    const bad = run('ws-gateway', { payload: 'not-json{' }, flow, makeNode());
    check('bad json -> log only', bad && bad[0] && !bad[1]);

    const v2 = run('ws-gateway', {
        payload: JSON.stringify({ role: 'postman', kind: 'evt', event: 'hello' }),
    }, flow, makeNode());
    check('v2 frame -> bad_version log', v2 && v2[0] && v2[0].payload.topic === 'up:bad_version');
}

/* ---- 10. sweep: pending timeout + offline ---- */
{
    const flow = makeFlow();
    flow.set('pending', {
        req_old: { device_id: 'esp32-abc123', msg: { res: 'R2' }, due_at: Date.now() - 1 },
        req_new: { device_id: 'esp32-abc123', msg: { res: 'R3' }, due_at: Date.now() + 99999 },
    });
    flow.set('devices', {
        stale: { session: 's1', status: 'online', last_seen: Date.now() - 120000 },
        fresh: { session: 's2', status: 'online', last_seen: Date.now() },
    });
    const out = run('sweep-gateway', {}, flow, makeNode());
    const msgs = Array.isArray(out) ? out : (out ? [out] : []);
    check('sweep -> expired replied 504 timeout',
        msgs.length === 1 && msgs[0].statusCode === 504
        && msgs[0].payload.error === 'timeout' && msgs[0].payload.request_id === 'req_old');
    check('sweep -> expired removed, fresh kept',
        !flow.store.pending.req_old && !!flow.store.pending.req_new);
    check('sweep -> timeout in results history',
        !!(flow.store.results || []).find(r => r.id === 'req_old' && r.error === 'timeout'));
    check('sweep -> stale offline, fresh online',
        flow.store.devices.stale.status === 'offline'
        && flow.store.devices.fresh.status === 'online');
}

/* ---- 11. /health counters ---- */
{
    const flow = makeFlow();
    flow.set('devices', {
        a: { session: 's1', status: 'online', last_seen: Date.now() },
        b: { session: 's2', status: 'offline', last_seen: Date.now() },
    });
    flow.set('pending', { req_x: { device_id: 'a', msg: {}, due_at: Date.now() + 9999 } });
    const out = run('health', {}, flow, makeNode());
    check('/health counters',
        out.statusCode === 200 && out.payload.ok === true
        && out.payload.devices === 2 && out.payload.online === 1
        && out.payload.pending === 1 && out.payload.uptime_s >= 0,
        JSON.stringify(out.payload));
}

/* ---- 12. matched result -> debug event + history + /results ---- */
{
    const flow = makeFlow();
    flow.set('pending', {
        req_h: { device_id: 'esp32-abc123', msg: { res: 'R' }, sent_at: Date.now() - 1500, due_at: Date.now() + 99999 },
    });
    const out = run('ws-gateway', {
        payload: JSON.stringify({ v: 3, type: 'result', id: 'req_h', status: 200, body: '{}' }),
    }, flow, makeNode());
    check('matched result -> debug event',
        out && out[0] && out[0].payload.topic === 'result'
        && out[0].payload.id === 'req_h' && out[0].payload.status === 200);
    check('matched result -> reply still emitted', !!(out && out[1] && out[1].length === 1));

    const hist = flow.store.results || [];
    check('matched result -> history record',
        hist.length === 1 && hist[0].id === 'req_h' && hist[0].ms >= 1400);

    run('ws-gateway', {
        payload: JSON.stringify({ v: 3, type: 'result', id: 'ghost', status: 200, body: 'x' }),
    }, flow, makeNode());
    const rl = run('results-list', { req: { query: {} } }, flow, makeNode());
    check('/results returns newest first, unmatched excluded',
        rl.statusCode === 200 && rl.payload.ok === true
        && rl.payload.count === 1 && rl.payload.results[0].id === 'req_h');
}

console.log(failures === 0 ? '\nALL PASS' : `\n${failures} FAILURE(S)`);
process.exit(failures === 0 ? 0 : 1);
