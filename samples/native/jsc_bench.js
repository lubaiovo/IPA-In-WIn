// Run in NativeWebSession. tests/verify_web_jsc.py sets "only" to the case name or "all".
const send = s => window.webkit.messageHandlers.interaction.postMessage(s);
function run(only) {
    "use strict";
    const out = [];
    function bench(name, n, fn, expected) {
        if (only !== 'all' && only !== name) return;
        const times = [];
        for (let pass = 0; pass < 4; ++pass) {
            const t = performance.now();
            let sum = 0;
            for (let i = 0; i < n; ++i) sum += fn(i);
            times.push((performance.now() - t).toFixed(1));
            if (sum !== expected) throw Error(name + ' sum ' + sum);
        }
        out.push(name + '=' + expected + ' ms ' + times.join('/'));
    }
    const objects = [{x:1}, {y:2,x:3}, {z:4,y:5,x:6}, {x:10,w:8}];
    bench('property', 200000, i => objects[i & 3].x, 1000000);
    const a = Array.from({length:128}, (_, i) => i);
    bench('array', 4000, () => {
        let sum = 0;
        for (let j = 0; j < a.length; ++j) sum += a[j];
        return sum;
    }, 32512000);
    const re = /^[a-z]+-[0-9]{2,5}$/i;
    bench('regexp', 30000, i => +re.test(i & 1 ? 'Reply-345' : 'Reply-abc'), 15000);
    bench('json', 3000, i => JSON.parse(JSON.stringify({v:[i,2,3]})).v[0], 4498500);
    const add = x => y => x + y, f = [add(2), add(4)];
    bench('closure', 100000, i => f[i & 1](i & 1), 350000);
    if (only === 'all' || only === 'wasm') {
        if (typeof WebAssembly === 'undefined') out.push('wasm unavailable');
        else {
            // (func (export "f") (param i32) (result i32) local.get 0 i32.const 1 i32.add)
            const bytes = new Uint8Array([0,97,115,109,1,0,0,0,1,6,1,96,1,127,1,127,
                3,2,1,0,7,5,1,1,102,0,0,10,9,1,7,0,32,0,65,1,106,11]);
            const inc = new WebAssembly.Instance(new WebAssembly.Module(bytes)).exports.f;
            bench('wasm', 30000, i => inc(i), 450015000);
        }
    }
    if (!out.length) throw Error("unknown case");
    return out.join(", ");
}
try {
    send("passed " + run(only));
} catch (e) {
    send("failed " + e);
}
send("saved"); // NativeWebSession exits after receiving this message.
