import { afterEach, describe, expect, it } from 'vitest';
import { api, ApiError, errorMessage, NO_ANSWER, setFetch } from '../src/api/client';

const respond = (status: number, body: unknown) => async () => new Response(body === undefined ? '' : typeof body === 'string' ? body : JSON.stringify(body), { status });

describe('API client', () => {
  afterEach(() => setFetch((...a) => fetch(...a)));

  it('shows the device’s sentence as it is', async () => {
    setFetch(respond(422, { error: '12.5 V is above the limit of 12 V.' }));
    const e = await api.output({ v_set: 12.5 }).catch((x: unknown) => x);
    expect(e).toBeInstanceOf(ApiError);
    expect((e as ApiError).status).toBe(422);
    expect(errorMessage(e)).toBe('12.5 V is above the limit of 12 V.');
  });

  it('marks 401 as needing the admin PIN', async () => {
    setFetch(respond(401, { error: 'This needs the admin PIN.' }));
    const e = (await api.limitsWrite({ v_max: 30 }).catch((x: unknown) => x)) as ApiError;
    expect(e.needsAdmin).toBe(true);
  });

  it('has a sentence for errors without a body', async () => {
    setFetch(respond(409, ''));
    expect(errorMessage(await api.local(true).catch((x: unknown) => x))).toBe('Not possible right now.');
    setFetch(respond(429, ''));
    expect(errorMessage(await api.adminUnlock('0000').catch((x: unknown) => x))).toMatch(/Too many wrong PINs/);
    setFetch(respond(503, 'not json'));
    expect(errorMessage(await api.stop().catch((x: unknown) => x))).toMatch(/HTTP 503/);
  });

  it('turns a network failure into a plain sentence', async () => {
    setFetch(async () => {
      throw new TypeError('Failed to fetch');
    });
    const e = (await api.status().catch((x: unknown) => x)) as ApiError;
    expect(e.status).toBe(0);
    expect(e.message).toBe(NO_ANSWER);
  });

  it('gives up when the body stalls after the headers (the heartbeat must not hang)', async () => {
    // Headers arrive, then the body never completes until the request is aborted.
    setFetch(async (_url, init) => {
      const signal = init?.signal;
      const body = new ReadableStream({
        start(controller) {
          signal?.addEventListener('abort', () => controller.error(new DOMException('aborted', 'AbortError')));
        },
      });
      return new Response(body, { status: 200 });
    });
    const e = (await api.status().catch((x: unknown) => x)) as ApiError;
    expect(e).toBeInstanceOf(ApiError);
    expect(e.status).toBe(0);
    expect(e.message).toBe(NO_ANSWER);
  }, 8000);

  it('sends JSON bodies and builds the history query', async () => {
    let seen: { url: string; init?: RequestInit } | null = null;
    setFetch(async (url, init) => {
      seen = { url: String(url), init };
      return new Response('{}', { status: 200 });
    });
    await api.output({ v_set: 5, on: true });
    expect(seen!.init?.method).toBe('POST');
    expect((seen!.init?.headers as Record<string, string>)['X-RD6024']).toBe('1');
    expect(JSON.parse(String(seen!.init?.body))).toEqual({ v_set: 5, on: true });
    await api.history(1234.7, ['out1.v', 'out1.i'], 2000);
    expect((seen!.init?.headers as Record<string, string>)['X-RD6024']).toBeUndefined();
    expect(seen!.url).toBe('/api/history?since_ms=1234&channels=out1.v,out1.i&max_points=2000');
  });
});
