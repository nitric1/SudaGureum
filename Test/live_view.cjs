const assert = require('node:assert/strict');
const {expect} = require('playwright/test');
const {watchSocket, readySocket} = require('./hold_socket.cjs');

// Observe Chrome's real network while the view remains quiet across former poll intervals.
async function watchLiveView(page) {
    await watchSocket(page);
    const active = new Set(), reads = [];
    // Destroyed documents can omit Playwright's close event; a navigation starts a new document measurement.
    page.on('framenavigated', frame => { if (frame === page.mainFrame()) active.clear(); });
    page.on('websocket', socket => { active.add(socket); socket.on('close', () => active.delete(socket)); });
    page.on('request', request => {
        const path = new URL(request.url()).pathname;
        if (['/updates', '/unread', '/mentions/updates', '/unread-channels/updates'].includes(path)) reads.push(path);
    });
    return async () => {
        await readySocket(page, 'account.open');
        await expect.poll(() => active.size).toBe(1);
        const before = reads.length;
        await page.waitForTimeout(3500);
        assert.equal(active.size, 1, 'Live view did not retain one actual WSS transport');
        assert.equal(await page.evaluate(() => window.socketProbe.connections.filter(socket => socket.readyState === 1).length), 1);
        assert.deepEqual(reads.slice(before), [], 'Quiet live view performed periodic HTTP update reads');
    };
}

module.exports = {watchLiveView};
