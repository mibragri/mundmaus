import { test, expect, type Page } from '@playwright/test';
import { gotoESP32, esp32Cooldown, fetchHTML, fetchJSON } from './api-helpers';

const ESP32_HOST = (process.env.ESP32_URL ?? 'http://192.168.178.86').replace(/^https?:\/\//, '');

test.describe('WebSocket connectivity', () => {
  test.afterEach(async ({ page }) => { await esp32Cooldown(page); });

  test('1. connect to ws://host:81 and receive initial message', async ({ page }) => {
    // Open the socket from the device's OWN page, not about:blank. Chromium does
    // not reliably open an insecure ws:// from an opaque/null-origin blank page
    // (these two tests failed the same way before any origin guard existed), and
    // no real client does that anyway — the games and portal are all served by
    // the device. This mirrors how the patient's games actually connect.
    await page.goto(`http://${ESP32_HOST}/`, { waitUntil: 'domcontentloaded' });
    const message = await page.evaluate(async (host) => {
      return new Promise<Record<string, unknown>>((resolve, reject) => {
        const ws = new WebSocket(`ws://${host}:81`);
        const timer = setTimeout(() => {
          ws.close();
          reject(new Error('WS timeout after 15s'));
        }, 15_000);
        ws.onmessage = (e) => {
          clearTimeout(timer);
          const data = JSON.parse(e.data);
          ws.close();
          resolve(data);
        };
        ws.onerror = () => {
          clearTimeout(timer);
          reject(new Error('WS connection error'));
        };
      });
    }, ESP32_HOST);
    expect(message).toBeTruthy();
    expect(message.type).toBe('wifi_status');
  });

  test('2. initial wifi_status message has required fields', async ({ page }) => {
    // Served-page origin, as in test 1 — see the note there.
    await page.goto(`http://${ESP32_HOST}/`, { waitUntil: 'domcontentloaded' });
    const message = await page.evaluate(async (host) => {
      return new Promise<Record<string, unknown>>((resolve, reject) => {
        const ws = new WebSocket(`ws://${host}:81`);
        const timer = setTimeout(() => {
          ws.close();
          reject(new Error('WS timeout after 15s'));
        }, 15_000);
        ws.onmessage = (e) => {
          clearTimeout(timer);
          const data = JSON.parse(e.data);
          ws.close();
          resolve(data);
        };
        ws.onerror = () => {
          clearTimeout(timer);
          reject(new Error('WS connection error'));
        };
      });
    }, ESP32_HOST);
    expect(message.type).toBe('wifi_status');
    expect(message).toHaveProperty('status');
    expect(message).toHaveProperty('ssid');
    expect(message).toHaveProperty('ip');
    expect(typeof message.ssid).toBe('string');
    expect(typeof message.ip).toBe('string');
  });

  test('3. portal opens a WebSocket and receives a frame from the device', async ({ page }) => {
    // This used to assert only that #upd-btn was attached. portal.cpp emits that
    // button unconditionally in the portal HTML, so the test passed with the
    // WebSocket server dead or never sending anything — it verified neither
    // half of its own name. Capture actual frames instead.
    const frames: string[] = [];
    page.on('websocket', ws => {
      ws.on('framereceived', f => {
        if (typeof f.payload === 'string') frames.push(f.payload);
      });
    });

    await gotoESP32(page, '/');

    await expect.poll(() => frames.length, {
      timeout: 15_000,
      message: 'portal opened no WebSocket, or the device sent no frame',
    }).toBeGreaterThan(0);

    // Whatever arrives must be a typed JSON message, not arbitrary bytes.
    const types = frames.map(f => {
      try { return JSON.parse(f).type; } catch { return null; }
    });
    expect(types.some(t => typeof t === 'string' && t.length > 0),
           `no typed JSON frame among: ${frames.slice(0, 3).join(' | ')}`).toBe(true);
  });

  // Sends one message from the device's own page and collects what arrives until `until` type has come
  // `count` times or the time is up.
  async function talk(page: Page, send: object | null, until: string, count: number, ms: number) {
    await page.goto(`http://${ESP32_HOST}/www/settings.html`, { waitUntil: 'domcontentloaded' });
    return page.evaluate(({ host, send, until, count, ms }) =>
      new Promise<Record<string, unknown>[]>(resolve => {
        const got: Record<string, unknown>[] = [];
        const ws = new WebSocket(`ws://${host}:81`);
        const done = () => { clearTimeout(timer); ws.onmessage = null; ws.close(); resolve(got); };
        const timer = setTimeout(done, ms);
        ws.onopen = () => { if (send) ws.send(JSON.stringify(send)); };
        ws.onmessage = e => {
          got.push(JSON.parse(e.data));
          if (got.filter(m => m.type === until).length >= count) done();
        };
      }), { host: ESP32_HOST, send, until, count, ms });
  }

  test('5. puff_status arrives on connect, is repeated and agrees with /api/sensor', async ({ page }) => {
    const got = await talk(page, null, 'puff_status', 3, 14_000);
    const states = got.filter(m => m.type === 'puff_status');
    expect(states.length).toBe(3);
    const { data } = await fetchJSON(page, '/api/sensor');
    expect(states[2].ready).toBe((data as { puff: { ready: boolean } }).puff.ready);
    const { html } = await fetchHTML(page, '/');
    expect(/id="puff-alert" role="alert" hidden/.test(html)).toBe(states[2].ready);
  });

  test('6. calibrate_done says whether the pressure sensor answered', async ({ page }) => {
    const got = await talk(page, { type: 'calibrate' }, 'calibrate_done', 1, 10_000);
    const done = got.find(m => m.type === 'calibrate_done');
    const { data } = await fetchJSON(page, '/api/sensor');
    const puff = (data as { puff: { stale: boolean } }).puff;
    expect(done?.puff_ok).toBe(!puff.stale);
    expect('puff_baseline' in done!).toBe(!puff.stale);
  });

  test('7. config_saved names the values the device runs', async ({ page }) => {
    const got = await talk(page, { type: 'config_save' }, 'config_saved', 1, 10_000);
    const saved = got.find(m => m.type === 'config_saved');
    const { data } = await fetchJSON(page, '/api/settings');
    expect(saved?.ok).toBe(true);
    expect(saved?.current).toEqual((data as { current: object }).current);
  });
});
