# Клиент И-1 и И-2

Нужен Python 3.10+. Тесты запускаются из корня репозитория без сервера:

```bash
python -B -m unittest discover -s tests/integration -v
```

## Пример чата

Запусти `python` из `tests/integration`. Укажи адрес работающего инициатора:

```python
from uuid import uuid4

from client.chat import ChatClient

chat = ChatClient("http://localhost:1042")
messages = [{"role": "user", "content": "Что такое рой?"}]
events_url = chat.send_chat(messages, str(uuid4()))

for event in chat.read_events(events_url):
    if event.event_type == "token":
        print(event.data["text"], end="", flush=True)
    elif event.event_type == "error":
        raise RuntimeError(event.data["message"])
    elif event.event_type == "done":
        print()
        break
```

Агент регистрируется через `join()`, получает `desired` через `heartbeat()`
и запрашивает выход через `leave()`. Путь `POST /agent/v1/leave` и заголовки
`X-Protocol-Version` и `Authorization: Bearer …` приняты в клиенте как
допущения, поскольку §6.1 их не уточняет.