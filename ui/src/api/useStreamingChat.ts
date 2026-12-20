import { onScopeDispose, reactive, shallowReadonly, watch, watchEffect } from 'vue';
import { CONTEXT_LIMIT, ft7Text, type ChatMessage, type ChatScreen } from '../chat';
import { cancelChat, ChatHttpError, estimateContext, getQueue, streamChat } from './chat.ts';
import type { ChatFailure, ChatMessageDto } from './events.ts';

const queueReason = {
  busy: 'Модель генерирует другой ответ',
  placing: 'Модель загружается',
  rebuild: 'Рой перестраивается',
};

const noticeText: Record<string, string> = {
  node_lost: ft7Text.rebuilding,
  rebuild_pending: ft7Text.rebuilding,
  rebuilding: ft7Text.rebuilding,
  weights_transfer: 'Передача весов модели',
  swarm_rebuilt: ft7Text.retry,
};

function newId() {
  const bytes = crypto.getRandomValues(new Uint8Array(16));
  bytes[6] = (bytes[6] & 15) | 64;
  bytes[8] = (bytes[8] & 63) | 128;
  const hex = Array.from(bytes, (byte) => byte.toString(16).padStart(2, '0')).join('');

  return [
    hex.slice(0, 8),
    hex.slice(8, 12),
    hex.slice(12, 16),
    hex.slice(16, 20),
    hex.slice(20),
  ].join('-');
}

function failureText(error: ChatFailure, status?: number, retryAfter?: string | null) {
  if (status === 413) return 'Размер запроса превышает 1 МиБ';
  if (status === 429 || error.code === 'queue_full') {
    return retryAfter && /^\d+$/.test(retryAfter)
      ? `${ft7Text.queueFull}. Повтор через ${retryAfter} с`
      : ft7Text.queueFull;
  }

  switch (error.code) {
    case 'model_not_started':
      return ft7Text.notStarted;
    case 'page_busy':
      return 'На этой странице уже выполняется запрос';
    case 'too_long':
      return error.input_tokens === undefined
        ? error.message || 'Диалог слишком длинный. Начните новый диалог'
        : ft7Text.tooLong(error.input_tokens, error.limit ?? CONTEXT_LIMIT);
    case 'insufficient_memory':
      return ft7Text.modelStopped;
    case 'cancelled':
      return 'Запрос отменён';
    case 'disbanded':
      return ft7Text.dissolved;
    case 'protocol_error':
      return 'Сервер отклонил запрос из-за ошибки протокола';
    default:
      return error.message || (status ? `Ошибка запроса (HTTP ${status})` : 'Ошибка генерации');
  }
}

export function useStreamingChat(isLive: () => boolean) {
  const screen = reactive<ChatScreen>({ messages: [], draft: '', usage: 0, action: 'send' });
  const pageId = newId();
  let nextId = 1;
  let history: ChatMessageDto[] = [];
  let completedUsage = 0;
  let active: { id: string; stream: AbortController } | undefined;

  function reset() {
    if (active) return;
    history = [];
    completedUsage = 0;
    Object.assign(screen, {
      messages: [],
      draft: '',
      usage: 0,
      notice: undefined,
      contextNote: undefined,
    });
  }

  async function interrupt() {
    const current = active;
    if (!current || screen.actionPending) return;
    screen.actionPending = true;

    try {
      await cancelChat(current.id);
    } catch (error) {
      if (active !== current) return;
      screen.actionPending = false;
      screen.notice = {
        tone: 'error',
        text:
          error instanceof ChatHttpError
            ? failureText(error.detail, error.status)
            : ft7Text.noConnection,
      };
    }
  }

  async function send() {
    const text = screen.draft;
    if (active || !text.trim()) return;

    const messages = [...history, { role: 'user' as const, content: text }];
    const current = { id: newId(), stream: new AbortController() };
    active = current;
    screen.action = 'cancel';
    screen.actionPending = true;
    screen.notice = { tone: 'info', text: 'Ожидание подтверждения запроса' };

    const user = { id: nextId++, role: 'user' as const, text };
    let answer: ChatMessage | undefined;
    let accepted = false;

    function fail(message: string) {
      screen.draft = text;
      if (answer?.text) {
        answer.generating = false;
        answer.note = 'Ответ незавершён';
      } else {
        screen.messages = screen.messages.filter(
          (item) => item.id !== user.id && item.id !== answer?.id,
        );
      }
      screen.notice = { tone: 'error', text: message };
    }

    try {
      for await (const event of streamChat(
        { request_id: current.id, page_id: pageId, messages, params: {} },
        current.stream.signal,
      )) {
        switch (event.type) {
          case 'accepted':
            accepted = true;
            screen.messages.push(user);
            screen.draft = '';
            screen.actionPending = false;
            screen.notice = undefined;
            break;

          case 'queued':
            screen.notice = {
              tone: 'info',
              text: ft7Text.queue(event.position),
              reason: queueReason[event.reason],
            };
            break;

          case 'started':
            if (!answer) {
              answer = reactive<ChatMessage>({
                id: nextId++,
                role: 'assistant',
                text: '',
                generating: true,
              });
              screen.messages.push(answer);
            }
            answer.generating = true;
            screen.action = 'stop';
            screen.contextNote = undefined;
            screen.usage = Math.min(100, Math.round((event.input_tokens / CONTEXT_LIMIT) * 100));
            if (event.attempt === 1) screen.notice = undefined;
            break;

          case 'token':
            if (answer) answer.text += event.text;
            break;

          case 'notice':
            screen.notice = {
              tone: 'warning',
              text: noticeText[event.code] ?? event.code,
              reason: [
                event.progress_pct === undefined ? '' : `${event.progress_pct} %`,
                event.eta_ms === undefined
                  ? ''
                  : `Осталось около ${Math.ceil(event.eta_ms / 1000)} с`,
              ]
                .filter(Boolean)
                .join(' · '),
            };
            break;

          case 'reset':
            if (answer) answer.text = '';
            screen.notice = { tone: 'info', text: ft7Text.retry };
            break;

          case 'done':
            screen.notice = undefined;
            screen.usage = Math.min(100, Math.round((event.context_tokens / CONTEXT_LIMIT) * 100));
            completedUsage = screen.usage;
            if (answer) {
              answer.generating = false;
              const actual = event.timings?.predicted_per_second;
              if (actual !== undefined) answer.speed = { actual, predicted: event.predicted_tok_s };
              if (event.reason === 'stopped') answer.note = ft7Text.stopped;
              if (event.reason === 'context_limit') answer.note = ft7Text.limit;
              if (event.reason === 'eos' && event.max_new_tokens_reached) {
                answer.note = ft7Text.answerLimit;
              }
              if (answer.text) history = [...messages, { role: 'assistant', content: answer.text }];
            } else if (event.reason === 'stopped') {
              screen.notice = { tone: 'info', text: ft7Text.stopped };
            }
            break;

          case 'error':
            fail(failureText(event));
            break;
        }
      }
    } catch (error) {
      if (!current.stream.signal.aborted) {
        fail(
          error instanceof ChatHttpError
            ? failureText(error.detail, error.status, error.retryAfter)
            : accepted
              ? ft7Text.connectionLost
              : ft7Text.noConnection,
        );
      }
    } finally {
      active = undefined;
      screen.actionPending = false;
      screen.action = 'send';
    }
  }

  watch(
    isLive,
    (enabled, _, onCleanup) => {
      if (!enabled) return;
      const controller = new AbortController();
      let timer: number;

      async function refresh() {
        try {
          const queue = await getQueue(controller.signal);
          if (!controller.signal.aborted) screen.queue = queue;
        } catch {
          if (!controller.signal.aborted) screen.queue = undefined;
        }
        if (!controller.signal.aborted) timer = window.setTimeout(() => void refresh(), 3000);
      }

      void refresh();
      onCleanup(() => {
        controller.abort();
        window.clearTimeout(timer);
      });
    },
    { immediate: true },
  );

  watchEffect((onCleanup) => {
    const draft = screen.draft;
    if (!isLive() || screen.action !== 'send') return;
    if (!draft.trim()) {
      screen.usage = completedUsage;
      screen.contextNote = undefined;
      return;
    }

    const messages = [...history, { role: 'user' as const, content: draft }];
    const controller = new AbortController();
    const timer = window.setTimeout(async () => {
      try {
        const estimate = await estimateContext(messages, controller.signal);
        if (controller.signal.aborted) return;
        screen.usage = Math.min(100, Math.max(0, Math.round(estimate.pct)));
        screen.contextNote =
          estimate.tokens === 0 && estimate.pct === 0 ? 'модель не запущена' : undefined;
      } catch (error) {
        if (controller.signal.aborted) return;
        if (
          error instanceof ChatHttpError &&
          (error.detail.code === 'model_not_started' ||
            (error.status === 409 && !error.detail.code))
        ) {
          screen.usage = 0;
          screen.contextNote = 'модель не запущена';
        }
      }
    }, 350);

    onCleanup(() => {
      controller.abort();
      window.clearTimeout(timer);
    });
  });

  onScopeDispose(() => active?.stream.abort());

  return {
    screen: shallowReadonly(screen),
    setDraft(text: string) {
      screen.draft = text;
    },
    send,
    reset,
    interrupt,
  };
}
