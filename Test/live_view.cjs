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
        if (['fetch', 'xhr', 'eventsource'].includes(request.resourceType())) reads.push(new URL(request.url()).pathname);
    });
    return async () => {
        await readySocket(page, 'account.open');
        await expect.poll(() => active.size).toBe(1);
        const [connection] = active;
        const before = reads.length;
        await page.waitForTimeout(3500);
        assert.equal(active.size, 1, 'Live view did not retain one actual WSS transport');
        assert.ok(active.has(connection), 'Quiet live view replaced its WSS connection');
        assert.equal(await page.evaluate(() => window.socketProbe.connections.length), 1, 'Page opened another WSS connection');
        assert.deepEqual(reads.slice(before), [], 'Quiet live view performed periodic HTTP update reads');
    };
}

module.exports = {watchLiveView};
