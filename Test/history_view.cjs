// Follow the same native disclosure control used by a person reading history.
async function openDetails(page) {
    const details = page.locator('#workspace-details');
    if (await details.count() && await details.getAttribute('open') === null)
        await details.locator(':scope > summary').click();
}
module.exports = {openDetails};
