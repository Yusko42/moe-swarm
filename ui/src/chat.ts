export const CONTEXT_LIMIT = 8192;

export interface ChatMessage {
  id: number;
  role: 'user' | 'assistant';
  text: string;
  generating?: boolean;
  note?: string;
  speed?: { actual: number; predicted: number };
}

export interface ChatNotice {
  tone: 'info' | 'warning' | 'error';
  text: string;
  reason?: string;
}

export type ChatAction = 'send' | 'stop' | 'cancel';

export interface ChatScreen {
  messages: ChatMessage[];
  draft: string;
  usage: number;
  action: ChatAction;
  actionPending?: boolean;
  queue?: { active: 0 | 1; waiting: number };
  contextNote?: string;
  notice?: ChatNotice;
}

export const actionLabels = {
  send: 'Отправить',
  stop: 'Остановить',
  cancel: 'Отменить',
} satisfies Record<ChatAction, string>;

export const ft7Text = {
  queue: (position: number) => `Вы в очереди: ${position}-й`,
  limit: 'Диалог достиг предела. Начните новый диалог',
  answerLimit: 'Достигнут лимит длины ответа. Можно продолжить диалог',
  tooLong: (tokens: number, limit = CONTEXT_LIMIT) =>
    `Диалог слишком длинный: ${tokens} токенов при пределе ${limit}. Начните новый диалог`,
  queueFull: 'Очередь заполнена. Повторите запрос позже',
  noConnection: 'Нет связи с роем. Проверьте сеть или обратитесь к инициатору роя',
  notStarted: 'Модель не запущена. Повторите запрос после запуска модели',
  stopped: 'Ответ остановлен',
  retry: 'Рой перестроен. Ответ генерируется заново',
  modelStopped: 'Модель остановлена: недостаточно оперативной памяти роя',
  connectionLost: 'Связь с роем потеряна',
  rebuilding: 'Рой перестраивается',
  dissolved: 'Рой распущен',
};
