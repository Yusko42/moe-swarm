import { reactive, shallowReadonly } from 'vue';
import { streamChat } from './chat';
import { CONTEXT_LIMIT, ft7Text, type ChatMessage, type ChatScreen } from '../chat';

export function useStreamingChat() {
  const screen = reactive<ChatScreen>({ messages: [], draft: '', usage: 0, action: 'send' });
  let nextId = 1;
  let controller: AbortController | undefined;
  let pending: ChatMessage | undefined;
  let answer: ChatMessage | undefined;

  function reset() {
    if (screen.action !== 'send') return;
    screen.messages = [];
    screen.draft = '';
    screen.usage = 0;
    screen.notice = undefined;
  }

  function interrupt() {
    if (!controller) return;
    controller.abort();
    controller = undefined;
    if (answer) {
      answer.generating = false;
      answer.note = ft7Text.stopped;
    } else if (pending) {
      screen.messages = screen.messages.filter((message) => message.id !== pending?.id);
      screen.draft = pending.text;
    }
    pending = undefined;
    answer = undefined;
    screen.notice = undefined;
    screen.action = 'send';
  }

  async function send() {
    const text = screen.draft;
    if (!text.trim() || screen.action !== 'send') return;

    const request = {
      messages: [
        ...screen.messages.map(({ role, text }) => ({ role, content: text })),
        { role: 'user' as const, content: text },
      ],
    };
    const current = new AbortController();
    controller = current;
    pending = { id: nextId++, role: 'user', text };
    screen.action = 'cancel';
    screen.notice = undefined;

    try {
      for await (const event of streamChat(request, current.signal)) {
        if (controller !== current) return;
        switch (event.type) {
          case 'accepted':
            if (pending) screen.messages.push(pending);
            screen.draft = '';
            screen.notice = {
              tone: 'info',
              text: ft7Text.queue(1),
              reason: 'Модель завершает предыдущий ответ',
            };
            break;
          case 'started':
            answer = reactive<ChatMessage>({
              id: nextId++,
              role: 'assistant',
              text: '',
              generating: true,
            });
            screen.messages.push(answer);
            screen.notice = undefined;
            screen.action = 'stop';
            break;
          case 'token':
            if (answer) answer.text += event.text;
            break;
          case 'done':
            if (answer) {
              answer.generating = false;
              answer.speed = { actual: event.actualTps, predicted: event.predictedTps };
            }
            screen.usage = Math.min(
              100,
              Math.max(0, Math.round((event.usedTokens / CONTEXT_LIMIT) * 100)),
            );
            break;
        }
      }
    } catch {
      if (controller !== current) return;
      if (answer) {
        answer.generating = false;
        screen.notice = { tone: 'error', text: ft7Text.connectionLost };
      } else {
        screen.messages = screen.messages.filter((message) => message.id !== pending?.id);
        screen.draft = text;
        screen.notice = { tone: 'error', text: ft7Text.noConnection };
      }
    } finally {
      if (controller === current) {
        controller = undefined;
        pending = undefined;
        answer = undefined;
        screen.action = 'send';
      }
    }
  }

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
