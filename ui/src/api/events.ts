// Dev contract. Update the DTOs and decoder here once the И-2 schema is approved.
export const CHAT_ENDPOINT = '/api/v1/chat';

export interface ChatRequest {
  messages: { role: 'user' | 'assistant'; content: string }[];
}

export type ChatEvent =
  | { type: 'accepted' }
  | { type: 'started' }
  | { type: 'token'; text: string }
  | { type: 'done'; actualTps: number; predictedTps: number; usedTokens: number };

export function decodeChatEvent(name: string, data: string): ChatEvent | undefined {
  switch (name) {
    case 'accepted':
    case 'started':
      return { type: name };
    case 'token': {
      const payload = JSON.parse(data) as { text?: unknown } | null;
      if (typeof payload?.text === 'string') return { type: name, text: payload.text };
      break;
    }
    case 'done': {
      const payload = JSON.parse(data) as Record<
        'actualTps' | 'predictedTps' | 'usedTokens',
        unknown
      > | null;
      if (
        typeof payload?.actualTps === 'number' &&
        typeof payload.predictedTps === 'number' &&
        typeof payload.usedTokens === 'number'
      ) {
        return {
          type: name,
          actualTps: payload.actualTps,
          predictedTps: payload.predictedTps,
          usedTokens: payload.usedTokens,
        };
      }
      break;
    }
    default:
      return undefined;
  }

  throw new Error('Некорректное событие потока');
}
