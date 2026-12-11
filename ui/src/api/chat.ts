import { CHAT_ENDPOINT, decodeChatEvent, type ChatEvent, type ChatRequest } from './events';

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
  const response = await fetch(CHAT_ENDPOINT, {
    method: 'POST',
    headers: { Accept: 'text/event-stream', 'Content-Type': 'application/json' },
    body: JSON.stringify(request),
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
        if (event?.type === 'done') return;
        boundary = buffer.match(eventBoundary);
      }
    }
    throw new Error('Поток прервался до события done');
  } finally {
    await reader.cancel().catch(() => undefined);
    reader.releaseLock();
  }
}
