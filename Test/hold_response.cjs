const {expect} = require('playwright/test');

async function holdResponse(page, pathname) {
    await page.evaluate(path => {
        const original = window.fetch;
        window.capturedResponse = false;
        const hold = new Promise(resolve => { window.releaseResponse = resolve; });
        window.fetch = async (...args) => {
            if (new URL(args[0], location.href).pathname !== path) return original(...args);
            window.fetch = original;
            const response = await original(...args);
            window.capturedResponse = true;
            await hold;
            return response;
        };
    }, pathname);
    return {
        ready: () => expect.poll(() => page.evaluate(() => window.capturedResponse), {timeout: 15000}).toBe(true),
        release: () => page.evaluate(() => window.releaseResponse())
    };
}

module.exports = {holdResponse};
