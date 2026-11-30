const {expect} = require('playwright/test');

// Keep Chrome's native connection and capture complete application messages before delivery.
async function watchSocket(page) {
    await page.addInitScript(() => {
        const NativeSocket = window.WebSocket;
        const probe = window.socketProbe = {latest: {}, requests: [], connections: [], hold: null, errors: {}};
        window.WebSocket = class extends NativeSocket {
            constructor(...args) {
                super(...args);
                probe.connections.push(this);
                const operations = new Map();
                this.addEventListener('open', event => {
                    // Chrome's offline emulation can still complete a loopback WSS upgrade.
                    if (probe.outage) { event.stopImmediatePropagation(); this.close(); }
                });
                this.send = data => {
                    const request = JSON.parse(data);
                    probe.requests.push(request);
                    operations.set(request.id, request.op);
                    if (probe.errors[request.op]) {
                        const code = probe.errors[request.op].shift();
                        if (!probe.errors[request.op].length) delete probe.errors[request.op];
                        setTimeout(() => this.dispatchEvent(new MessageEvent('message', {data: JSON.stringify({
                            type: 'error', id: request.id, error: {code}})})), 0);
                        return;
                    }
                    super.send(data);
                };
                this.addEventListener('message', event => {
                    // Replay uses dispatchEvent, so it must not replace the captured network frame.
                    if (!event.isTrusted) return;
                    if (probe.outage) { event.stopImmediatePropagation(); return; }
                    const frame = JSON.parse(event.data);
                    const name = frame.event || operations.get(frame.id);
                    if (!name) return;
                    if (frame.id) operations.delete(frame.id);
                    probe.latest[name] = frame;
                    if (probe.drop === name) {
                        event.stopImmediatePropagation();
                        return;
                    }
                    if (probe.hold?.name === name && !probe.hold.frame) {
                        Object.assign(probe.hold, {frame, socket: this});
                        event.stopImmediatePropagation();
                    }
                });
            }
        };
    });
}

async function readySocket(page, op = 'conversation.open') {
    await page.waitForFunction(name => window.socketProbe?.latest[name]?.type === 'result', op);
}

async function lastFrame(page, name) {
    return (await page.waitForFunction(key => window.socketProbe?.latest[key], name)).jsonValue();
}

async function replayFrame(page, frame) {
    await page.evaluate(message => {
        const socket = window.socketProbe.connections.at(-1);
        socket.dispatchEvent(new MessageEvent('message', {data: JSON.stringify(message)}));
    }, frame);
}

async function holdSocketFrame(page, name) {
    await page.evaluate(name => { window.socketProbe.hold = {name}; }, name);
    return {
        ready: () => expect.poll(() => page.evaluate(() => !!window.socketProbe.hold?.frame),
            {timeout: 15000}).toBe(true),
        release: () => page.evaluate(() => {
            const held = window.socketProbe.hold;
            window.socketProbe.hold = null;
            if (held?.frame)
                held.socket.dispatchEvent(new MessageEvent('message', {data: JSON.stringify(held.frame)}));
        })
    };
}

module.exports = {watchSocket, readySocket, lastFrame, replayFrame, holdSocketFrame};
