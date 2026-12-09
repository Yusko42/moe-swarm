import json
from urllib.parse import urljoin
from urllib.request import Request, urlopen


class HttpClient:
    def __init__(self, base_url: str, *, timeout: float = 30):
        self.base_url = base_url.rstrip("/") + "/"
        self.timeout = timeout

    def open(self, method, path, payload=None, *, accept="application/json", headers=None):
        request_headers = {"Accept": accept, **(headers or {})}
        data = None
        if payload is not None:
            data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
            request_headers["Content-Type"] = "application/json"

        request = Request(urljoin(self.base_url, path), data=data, headers=request_headers, method=method)
        return urlopen(request, timeout=self.timeout)

    def json(self, method, path, payload=None, *, headers=None):
        with self.open(method, path, payload, headers=headers) as response:
            body = response.read()
        return json.loads(body) if body else None