import asyncio
import logging
import uvicorn
import server
from starlette.websockets import WebSocket

logging.getLogger("websockets").setLevel(logging.DEBUG)

_original_send = WebSocket.send

async def traced_send(self, message):
    try:
        await _original_send(self, message)
    except Exception as exc:
        print("SEND_ERROR", type(exc).__name__, str(exc), flush=True)
        raise

WebSocket.send = traced_send

from uvicorn.protocols.websockets.websockets_impl import WebSocketProtocol
import traceback

_original_fail = WebSocketProtocol.fail_connection

def traced_fail(self, code=1011, reason=""):
    print("FAIL_CONNECTION", code, reason, flush=True)
    print("".join(traceback.format_stack()[-10:-1]), flush=True)
    return _original_fail(self, code, reason)

WebSocketProtocol.fail_connection = traced_fail

_original_close = WebSocketProtocol.close

def traced_close(self, code=1000, reason=""):
    print("PROTOCOL_CLOSE", code, reason, flush=True)
    print("".join(traceback.format_stack()[-12:-1]), flush=True)
    return _original_close(self, code, reason)

WebSocketProtocol.close = traced_close

_original_terminal = server.ws_terminal

async def traced_terminal(ws):
    try:
        await _original_terminal(ws)
    except BaseException as exc:
        print("TERMINAL_EXCEPTION", type(exc).__name__, str(exc), flush=True)
        traceback.print_exc()
        raise

for route in server.app.routes:
    if getattr(route, "path", None) == "/WSterminal":
        route.endpoint = traced_terminal

async def feed_terminal_audio():
    while True:
        for queue in list(server._terminal_out.values()):
            server._terminal_offer(queue, server.TERMINAL_CHAN_RX_AUDIO, b"\0" * 640)
        await asyncio.sleep(0.02)

feed_started = False

@server.app.middleware("http")
async def start_feed_once(request, call_next):
    global feed_started
    if not feed_started:
        feed_started = True
        asyncio.create_task(feed_terminal_audio())
    return await call_next(request)

uvicorn.run(server.app, host="127.0.0.1", port=8891, log_level="debug")
