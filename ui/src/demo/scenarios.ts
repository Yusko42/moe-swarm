import { ft7Text, type ChatMessage, type ChatScreen } from '../chat';

const draft = 'Как рой распределяет модель между узлами?';
const question = 'Что происходит после отправки запроса к модели?';
const answer =
  'После отправки инициатор проверяет запрос и доступность модели. Если модель готова, узлы начинают совместное вычисление ответа.\n\n' +
  'Браузер показывает новые токены по мере поступления. Когда генерация заканчивается, под ответом появляется фактическая и прогнозируемая скорость.';
const partial = 'После отправки инициатор проверяет запрос и доступность модели.';
const longAnswer = [
  'Сначала инициатор проверяет, помещается ли запрос вместе с историей в контекст модели.',
  'Для расчёта учитываются служебный промпт, запросы, ответы и токены форматирования. Предел диалога составляет 8192 токена.',
  'Если модель готова и очередь пуста, генерация начинается сразу. Когда модель занята, запрос ждёт своей очереди.',
  'Узлы обрабатывают назначенные им части модели. Клиент получает сгенерированные токены потоком и добавляет их к ответу.',
  'Если один из узлов становится недоступен, рой пытается перестроиться. Успешная перестройка позволяет начать генерацию заново.',
  'Длинное слово для проверки переноса\nсверхдлинныйидентификаторбезпробеловкоторыйдолженпереноситьсянаузкомэкране',
  answer,
  answer,
  partial,
].join('\n\n');

const existing: ChatMessage[] = [
  { id: 1, role: 'user', text: 'Что такое MoE Swarm?' },
  {
    id: 2,
    role: 'assistant',
    text: 'MoE Swarm запускает модель на нескольких узлах. Узлы совместно обрабатывают запрос и передают результат пользователю.',
    speed: { actual: 23.8, predicted: 26.4 },
  },
];

const pending: ChatMessage[] = [...existing, { id: 3, role: 'user', text: question }];
const withAnswer = (
  text: string,
  extras: Pick<ChatMessage, 'generating' | 'note' | 'speed'> = {},
): ChatMessage[] => [...pending, { id: 4, role: 'assistant', text, ...extras }];

const idle: ChatScreen = { messages: [], draft: '', usage: 0, action: 'send' };
const active: ChatScreen = { ...idle, messages: pending, usage: 14, action: 'stop' };
const restored: ChatScreen = { ...idle, messages: existing, draft: question, usage: 12 };

export const scenarios = {
  empty: { label: 'Пустое поле', screen: idle },
  ready: { label: 'Готов к отправке', screen: { ...idle, draft } },
  queued: {
    label: 'В очереди',
    screen: {
      ...active,
      action: 'cancel',
      notice: { tone: 'info', text: ft7Text.queue(3), reason: 'Модель генерирует другой ответ' },
    },
  },
  generating: {
    label: 'Идёт ответ',
    screen: { ...active, messages: withAnswer(answer, { generating: true }) },
  },
  completed: {
    label: 'Ответ завершён',
    screen: {
      ...idle,
      messages: withAnswer(longAnswer, { speed: { actual: 24.6, predicted: 27.1 } }),
      draft,
      usage: 37,
    },
  },
  stopped: {
    label: 'Ответ остановлен',
    screen: { ...idle, messages: withAnswer(partial, { note: ft7Text.stopped }), draft, usage: 19 },
  },
  limit: {
    label: 'Предел диалога',
    screen: { ...idle, messages: withAnswer(partial, { note: ft7Text.limit }), draft, usage: 100 },
  },
  'error-too-long': {
    label: 'Ошибка · диалог слишком длинный',
    screen: { ...restored, notice: { tone: 'error', text: ft7Text.tooLong(8450) } },
  },
  'error-queue-full': {
    label: 'Ошибка · очередь заполнена',
    screen: { ...restored, notice: { tone: 'error', text: ft7Text.queueFull } },
  },
  'error-no-connection': {
    label: 'Ошибка · нет связи до ответа',
    screen: { ...restored, notice: { tone: 'error', text: ft7Text.noConnection } },
  },
  'error-model-not-started': {
    label: 'Ошибка · модель не запущена',
    screen: { ...restored, notice: { tone: 'error', text: ft7Text.notStarted } },
  },
  rebuilding: {
    label: 'Перестройка во время ответа',
    screen: {
      ...active,
      messages: withAnswer(partial),
      notice: { tone: 'warning', text: ft7Text.rebuilding },
    },
  },
  retrying: {
    label: 'Повтор после перестройки',
    screen: {
      ...active,
      messages: withAnswer('Генерация начинается с исходного запроса.', { generating: true }),
      notice: { tone: 'info', text: ft7Text.retry },
    },
  },
  'model-stopped': {
    label: 'Модель остановлена',
    screen: {
      ...idle,
      messages: withAnswer(partial, { note: 'Ответ незавершён' }),
      draft,
      usage: 19,
      notice: { tone: 'error', text: ft7Text.modelStopped },
    },
  },
  'connection-lost': {
    label: 'Связь потеряна',
    screen: {
      ...idle,
      messages: withAnswer(partial),
      draft,
      usage: 19,
      notice: { tone: 'error', text: ft7Text.connectionLost },
    },
  },
  dissolved: {
    label: 'Рой распущен',
    screen: {
      ...idle,
      messages: withAnswer(partial),
      draft,
      usage: 19,
      notice: { tone: 'warning', text: ft7Text.dissolved },
    },
  },
} satisfies Record<string, { label: string; screen: ChatScreen }>;

export type ScenarioId = keyof typeof scenarios;

export function isScenarioId(value: string | null): value is ScenarioId {
  return value !== null && Object.hasOwn(scenarios, value);
}
