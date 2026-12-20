export const CHAT_ENDPOINT = '/api/v1/chat';

export interface ChatMessageDto {
  role: 'user' | 'assistant' | 'system';
  content: string;
}

export interface ChatRequest {
  request_id: string;
  page_id?: string;
  messages: ChatMessageDto[];
  max_new_tokens?: number;
  params: Record<string, unknown>;
}

export interface ChatFailure {
  code?: string;
  message?: string;
  input_tokens?: number;
  limit?: number;
}

type EventData = {
  accepted: { request_id: string; attempt: 1 | 2 };
  queued: { position: number; reason: 'busy' | 'placing' | 'rebuild' };
  started: { input_tokens: number; attempt: 1 | 2; deployment_id: number | string };
  token: { text: string };
  notice: { code: string; progress_pct?: number; eta_ms?: number };
  reset: { attempt: 2; deployment_id: number | string };
  done: {
    reason: 'eos' | 'context_limit' | 'stopped';
    max_new_tokens_reached?: boolean;
    output_tokens: number;
    context_tokens: number;
    predicted_tok_s: number;
    timings?: { predicted_per_second?: number };
  };
  error: ChatFailure;
};

export type ChatEvent = { [K in keyof EventData]: { type: K } & EventData[K] }[keyof EventData];

const eventNames = new Set([
  'accepted',
  'queued',
  'started',
  'token',
  'notice',
  'reset',
  'done',
  'error',
]);

export function decodeChatEvent(name: string, data: string): ChatEvent | undefined {
  if (!eventNames.has(name)) return;
  const payload: unknown = JSON.parse(data);
  if (!payload || typeof payload !== 'object' || Array.isArray(payload)) {
    throw new Error('Некорректное событие И-2');
  }
  return { ...payload, type: name } as ChatEvent;
}
