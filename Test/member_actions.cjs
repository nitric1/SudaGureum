// Open the one native disclosure shared by all current-member actions.
async function openMemberActions(page, nickname) {
  const trigger = page.getByRole('button', {name: 'Actions for ' + nickname, exact: true});
  const menu = trigger.locator('..');
  if (await menu.getAttribute('open') === null) await trigger.click();
  return menu;
}
module.exports = {openMemberActions};
