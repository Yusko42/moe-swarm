// @vitest-environment jsdom
import { afterEach, describe, expect, it, vi } from 'vitest';
import { createApp, h, nextTick, type App as VueApp } from 'vue';
import App from '../../src/App.vue';
import ChatMessage from '../../src/components/ChatMessage.vue';
import { busyStates, stateNames } from '../../src/states';

let app: VueApp | undefined;

function unmount() {
  app?.unmount();
  app = undefined;
}

afterEach(() => {
  unmount();
  vi.unstubAllGlobals();
});

function open(query: string) {
  unmount();
  document.body.innerHTML = '<div id="app"></div>';
  history.replaceState(null, '', query);
  app = createApp(App);
  app.mount('#app');
}

describe('static page', () => {
  it.each(Object.keys(stateNames))('renders %s with no requests', (state) => {
    const fetch = vi.fn();
    vi.stubGlobal('fetch', fetch);
    open(`?state=${state}`);
    expect(document.querySelector('h1')?.textContent).toBe('Чат с роем');
    const busy = busyStates.some((value) => value === state);
    const send = document.querySelector<HTMLButtonElement>('#send')!;
    expect(send.textContent?.trim()).toBe(
      state === 'queued' ? 'Отменить' : busy ? 'Остановить' : 'Отправить',
    );
    expect(send.disabled).toBe(state === 'empty');
    expect(
      document.querySelector<HTMLButtonElement>('#new-chat')!.disabled,
    ).toBe(busy);
    send.click();
    expect(fetch).not.toHaveBeenCalled();
  });

  it('updates whitespace validation and state URL, restores question for error', async () => {
    open('?state=empty');
    const input = document.querySelector<HTMLTextAreaElement>('#prompt')!;
    const send = document.querySelector<HTMLButtonElement>('#send')!;
    input.value = '   ';
    input.dispatchEvent(new Event('input'));
    await nextTick();
    expect(send.disabled).toBe(true);
    input.value = 'Вопрос';
    input.dispatchEvent(new Event('input'));
    await nextTick();
    expect(send.disabled).toBe(false);
    const state = document.querySelector<HTMLSelectElement>('#state')!;
    state.value = 'error';
    state.dispatchEvent(new Event('change'));
    await nextTick();
    expect(location.search).toBe('?state=error&error=5.2');
    expect(input.value).toContain('Объясни');
    document.querySelector<HTMLButtonElement>('#new-chat')!.click();
    await nextTick();
    expect(state.value).toBe('empty');
  });

  it.each([
    [
      '5.2',
      'Диалог слишком длинный: 8240 токенов при пределе 8192. Начните новый диалог',
    ],
    ['5.3', 'Очередь заполнена. Повторите запрос позже'],
    ['5.4', 'Нет связи с роем. Проверьте сеть или обратитесь к инициатору роя'],
    ['5.5', 'Модель не запущена. Повторите запрос после запуска модели'],
  ])('shows the exact text of requirement %s', (code, message) => {
    open(`?state=error&error=${code}`);
    expect(document.querySelector('#notice')!.textContent?.trim()).toBe(
      message,
    );
    expect(
      document.querySelector<HTMLTextAreaElement>('#prompt')!.value,
    ).toContain('Объясни');
  });

  it('shows exact supplied status texts and resets unfinished text on retry', () => {
    open('?state=stopped');
    expect(document.querySelector('.message-footer')!.textContent).toBe(
      'Ответ остановлен',
    );
    open('?state=limit');
    expect(document.querySelector('.message-footer')!.textContent).toBe(
      'Диалог достиг предела. Начните новый диалог',
    );
    open('?state=retrying');
    expect(document.querySelector('#notice')!.textContent?.trim()).toBe(
      'Рой перестроен. Ответ генерируется заново',
    );
    expect(
      document.querySelector('.message--assistant .message-text')!.textContent,
    ).toBe('');
    open('?state=model-stopped');
    expect(document.querySelector('#notice')!.textContent?.trim()).toBe(
      'Модель остановлена: недостаточно оперативной памяти роя',
    );
    open('?state=disconnected');
    expect(document.querySelector('#notice')!.textContent?.trim()).toBe(
      'Связь с роем потеряна',
    );
  });

  it('renders untrusted message content as plain text', () => {
    const root = document.createElement('div');
    app = createApp({
      render: () =>
        h(ChatMessage, {
          message: {
            role: 'assistant',
            text: '<img src="https://example.com/x" onerror="alert(1)">',
          },
        }),
    });
    app.mount(root);
    expect(root.querySelector('.message-text img')).toBeNull();
    expect(root.querySelector('.message-text')?.textContent).toContain('<img');
  });
});
