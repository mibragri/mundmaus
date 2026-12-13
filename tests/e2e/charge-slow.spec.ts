import { test, expect } from '@playwright/test';
import { gotoGame, LOCAL } from './helpers';

const games = [
  { game: 'chess', dir: 'up', position: 'ui.cursor[0]', ready: "ui.phase === 'playing' && game.turn === W" },
  { game: 'solitaire', dir: 'right', position: 'navCol' },
  { game: 'memo', dir: 'right', position: 'state.cursor', ready: "state.phase === 'playing'" },
  { game: 'freecell', dir: 'right', position: 'navCol' },
  { game: 'vier-gewinnt', dir: 'right', position: 'ui.cursorCol', ready: "ui.phase === 'playing' && !ui.aiThinking" },
  { game: 'muehle', dir: 'down', position: 'ui.cursor', ready: "ui.phase === 'playing'" },
];

const cases = [
  { cooldown: 2500, intensity: 0.3, holdMs: 10_000, minSteps: 1 },
  { cooldown: 2500, intensity: 1, holdMs: 6000, minSteps: 2 },
  { cooldown: 1000, intensity: 1, holdMs: 2500, minSteps: 2 },
];

test.describe('Continuous navigation charge', () => {
  test.skip(!LOCAL, 'Requires the local game server');
  test.describe.configure({ timeout: 45_000 });

  for (const { game, dir, position, ready } of games) {
    for (const { cooldown, intensity, holdMs, minSteps } of cases) {
      test(`${game}: ${cooldown} ms cooldown at intensity ${intensity}`, async ({ page }) => {
        if (cooldown === 2500) {
          await page.route('**/api/settings', route => route.fulfill({
            status: 200, json: { current: { NAV_COOLDOWN_MS: cooldown } },
          }));
        }
        const settings = page.waitForResponse('**/api/settings');
        await gotoGame(page, game);
        expect((await settings).status()).toBe(cooldown === 2500 ? 200 : 404);
        await expect.poll(() => page.evaluate('navCooldown')).toBe(cooldown);

        if (ready) {
          await page.keyboard.press('Enter');
          await page.waitForFunction(ready);
        }

        // Each route moves in one direction without wrapping. Muehle's point IDs
        // aren't consecutive, so count distinct positions including the start.
        const start = await page.evaluate(position);
        const result = await page.evaluate(`new Promise(resolve => {
          const positions = new Set([${position}]);
          const hold = () => {
            positions.add(${position});
            onDeviceMessage({ type: 'nav_hold', dir: '${dir}', intensity: ${intensity} });
          };
          hold();
          const timer = setInterval(hold, 100);
          setTimeout(() => {
            clearInterval(timer);
            onDeviceMessage({ type: 'nav_release' });
            positions.add(${position});
            resolve({ end: ${position}, steps: positions.size - 1, active: charge.active });
          }, ${holdMs});
        })`);
        expect(result.end).not.toBe(start);
        expect(result.steps).toBeGreaterThanOrEqual(minSteps);
        expect(result.active).toBe(false);

        await page.waitForTimeout(3000);
        expect(await page.evaluate(position)).toBe(result.end);
        expect(await page.evaluate('charge.active')).toBe(false);
      });
    }
  }
});
