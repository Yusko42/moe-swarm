import { setTimeout as delay } from 'node:timers/promises';
import { type Plugin } from 'vite';
import { CHAT_ENDPOINT, type ChatEvent } from '../src/api/events.ts';

const answer =
  'Рой распределяет части модели по узлам с учётом доступной оперативной памяти. ' +
  'Когда пользователь отправляет запрос, узлы совместно вычисляют ответ. ' +
  'Сгенерированные токены поступают в чат по мере готовности, поэтому текст появляется постепенно.';

export function chatMock(): Plugin {
  return {
    name: 'swarm-chat-mock',
    apply: 'serve',
    configureServer(server) {
      server.middlewares.use((request, response, next) => {
        if (request.url?.split('?', 1)[0] !== CHAT_ENDPOINT) return next();

        if (request.method !== 'POST') {
          response.writeHead(405, { Allow: 'POST' }).end();
          return;
        }

        request.resume();
        const controller = new AbortController();
        response.once('close', () => controller.abort());

        const stream = async () => {
          response.writeHead(200, {
            'Content-Type': 'text/event-stream; charset=utf-8',
            'Cache-Control': 'no-cache, no-transform',
          });
          const send = ({ type, ...data }: ChatEvent) => {
            response.write(`event: ${type}\ndata: ${JSON.stringify(data)}\n\n`);
          };

          send({ type: 'accepted' });
          await delay(800, undefined, { signal: controller.signal });
          send({ type: 'started' });
          for (const text of answer.match(/\S+\s*/gu) ?? []) {
            await delay(42, undefined, { signal: controller.signal });
            send({ type: 'token', text });
          }
          send({ type: 'done', actualTps: 24.6, predictedTps: 27.1, usedTokens: 410 });
          response.end();
        };

        void stream().catch((error: unknown) => {
          if (!controller.signal.aborted) {
            server.config.logger.error(String(error));
            response.destroy();
          }
        });
      });
    },
  };
}
