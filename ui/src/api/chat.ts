import {
  CHAT_ENDPOINT,
  decodeChatEvent,
  type ChatEvent,
  type ChatFailure,
  type ChatMessageDto,
  type ChatRequest,
} from './events.ts';

export class ChatHttpError extends Error {
  constructor(
    readonly status: number,
    readonly detail: ChatFailure,
    readonly retryAfter: string | null,
  ) {
    super(detail.message ?? `HTTP ${status}`);
  }
}

async function checkResponse(response: Response) {
  if (response.ok) return;
  const body = (await response.json().catch(() => null)) as
    (ChatFailure & { error?: ChatFailure }) | null;
  throw new ChatHttpError(
    response.status,
    body?.error ?? body ?? {},
    response.headers.get('Retry-After'),
  );
}

async function postJson(path: string, body?: unknown, signal?: AbortSignal) {
  const response = await fetch(path, {
    method: 'POST',
    headers: body === undefined ? undefined : { 'Content-Type': 'application/json' },
    body: body === undefined ? undefined : JSON.stringify(body),
    signal,
  });
  await checkResponse(response);
  return response;
}

export async function cancelChat(id: string) {
  await postJson(`${CHAT_ENDPOINT}/${encodeURIComponent(id)}/cancel`);
}

export async function estimateContext(messages: ChatMessageDto[], signal: AbortSignal) {
  const response = await postJson('/api/v1/context/estimate', { messages }, signal);
  return (await response.json()) as { tokens: number; limit: number; pct: number };
}

export async function getQueue(signal: AbortSignal) {
  const response = await fetch('/api/v1/state', { signal, cache: 'no-store' });
  await checkResponse(response);
  const state = (await response.json()) as { queue: { active: 0 | 1; waiting: number } };
  return state.queue;
}

const eventBoundary = /\r?\n\r?\n/;

function readEvent(block: string): ChatEvent | undefined {
  let name = 'message';
  const data: string[] = [];
  for (const line of block.split(/\r?\n/)) {
    if (line.startsWith('event:')) name = line.slice(6).replace(/^ /, '');
    if (line.startsWith('data:')) data.push(line.slice(5).replace(/^ /, ''));
  }
  if (data.length) return decodeChatEvent(name, data.join('\n'));
}

export async function* streamChat(
  request: ChatRequest,
  signal: AbortSignal,
): AsyncGenerator<ChatEvent> {
  const accepted = await postJson(CHAT_ENDPOINT, request, signal);
  const { request_id, events_url } = (await accepted.json()) as {
    request_id: string;
    events_url: string;
    attempt: 1 | 2;
  };
  if (request_id !== request.request_id || typeof events_url !== 'string' || !events_url) {
    throw new Error('Некорректное подтверждение И-2');
  }
  const url = new URL(events_url, location.href);
  if (url.origin !== location.origin) throw new Error('Некорректный адрес SSE');

  const response = await fetch(url, {
    headers: { Accept: 'text/event-stream' },
    cache: 'no-store',
    redirect: 'error',
    signal,
  });

  if (
    !response.ok ||
    !response.body ||
    !response.headers.get('content-type')?.toLowerCase().startsWith('text/event-stream')
  ) {
    throw new Error('Поток ответа недоступен');
  }

  const reader = response.body.getReader();
  const decoder = new TextDecoder();
  let buffer = '';

  try {
    while (true) {
      const { value, done } = await reader.read();
      if (done) break;
      buffer += decoder.decode(value, { stream: true });
      let boundary = buffer.match(eventBoundary);
      while (boundary?.index !== undefined) {
        const block = buffer.slice(0, boundary.index);
        buffer = buffer.slice(boundary.index + boundary[0].length);
        const event = readEvent(block);
        if (event) yield event;
        if (event?.type === 'done' || event?.type === 'error') return;
        boundary = buffer.match(eventBoundary);
      }
    }
    throw new Error('Связь с роем потеряна');
  } finally {
    await reader.cancel().catch(() => undefined);
    reader.releaseLock();
  }
}
