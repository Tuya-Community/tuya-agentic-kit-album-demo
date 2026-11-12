#!/usr/bin/env python3
"""album_power.py -- power supervisor for the PC album demo.

The viewer page is served by the demo itself, so when the demo is down
there is nowhere for a "power on" button to live. This supervisor owns the
viewer port whenever the demo is not running: the same URL always works --
power page when off, album when on. 开机 rebuilds the demo (cmake --build)
and launches it; when the demo exits (its viewer 关机 button, Ctrl-C, or a
crash) the port falls back to the power page.

Start once per WSL session:
    nohup python3 examples/posix/album/album_power.py >/tmp/album_power.log 2>&1 &
"""
import atexit
import http.server
import json
import os
import shutil
import subprocess
import sys
import threading
import time

PORT = int(os.environ.get("ALBUM_POWER_PORT", "8080"))
HERE = os.path.dirname(os.path.abspath(__file__))          # .../examples/posix/album
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))  # .../agentic_kit
BUILD = os.path.join(REPO, "build-examples")
BIN = os.path.join(BUILD, "album_demo")
DEMO_OUT = "/tmp/album_demo.out"
PIDFILE = os.path.expanduser("~/.album_power.pid")

state = {"power": "off", "log": ""}
power_on_requested = False

PAGE = """<!DOCTYPE html>
<html lang='zh'>
<head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>
<title>相册电源</title>
<style>
body{background:#101214;color:#e8e8e8;font:14px/1.5 system-ui,sans-serif;height:100vh;
     display:flex;align-items:center;justify-content:center}
#box{display:flex;flex-direction:column;align-items:center;gap:18px}
#box h2{font-size:22px;font-weight:400}
#st{color:#9aa0a6;font-size:15px;min-height:22px;text-align:center}
button{background:#23303d;color:#4da3ff;border:0;border-radius:8px;padding:14px 44px;
       cursor:pointer;font-size:17px}
button:hover{background:#2d4152}
#log{color:#c88;font:12px/1.4 monospace;white-space:pre-wrap;max-width:640px;
     max-height:40vh;overflow:auto;display:none;background:#181a1e;padding:10px;
     border-radius:6px}
</style></head>
<body><div id='box'>
<h2 id='title'>相册已关机</h2>
<div id='st'></div>
<button id='on'>开机（编译并运行）</button>
<pre id='log'></pre>
</div>
<script>
var clicked=false;
function $(id){return document.getElementById(id)}
$('on').onclick=function(){
  if(!confirm('开机：自动编译并运行相册 demo？'))return;
  clicked=true;
  $('title').textContent='正在开机…';
  $('st').textContent='编译并启动中，请稍候…';
  fetch('/api/power/on',{method:'POST'}).catch(function(){});
};
function tick(){
  fetch('/api/state').then(function(r){return r.json()}).then(function(j){
    if(j.power===undefined){location.href='/';return;}   /* demo is up */
    if(j.power==='error'){
      $('title').textContent='开机失败（编译错误）';
      $('st').textContent='';
      var l=$('log');l.style.display='block';l.textContent=j.log||'';
    }
  }).catch(function(){
    if(clicked)$('st').textContent='编译并启动中，请稍候…';
  });
  setTimeout(tick,1000);
}
tick();
</script></body></html>
"""


def pid_alive(pid):
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def already_running():
    try:
        with open(PIDFILE) as f:
            return pid_alive(int(f.read().strip()))
    except (OSError, ValueError):
        return False


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def _send(self, code, ctype, body):
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        if body:
            self.wfile.write(body)

    def do_GET(self):
        if self.path == "/":
            self._send(200, "text/html; charset=utf-8", PAGE.encode())
        elif self.path == "/api/state":
            self._send(200, "application/json; charset=utf-8",
                       json.dumps(state).encode())
        else:
            self._send(404, "text/plain", b"not found")

    def do_POST(self):
        global power_on_requested
        if self.path == "/api/power/on":
            power_on_requested = True
            self._send(204, "text/plain", b"")
        else:
            self._send(404, "text/plain", b"not found")


def serve_until_power_on():
    """Bind the port (waiting while the demo owns it) and serve the power
    page until someone clicks 开机."""
    global power_on_requested
    while True:
        try:
            srv = http.server.ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
            break
        except OSError:
            time.sleep(0.5)
    power_on_requested = False
    print(f"power page on http://127.0.0.1:{PORT}", flush=True)

    def watch():
        while not power_on_requested:
            time.sleep(0.2)
        srv.shutdown()

    threading.Thread(target=watch, daemon=True).start()
    srv.serve_forever()
    srv.server_close()


def tail(text, n=20):
    return "\n".join(text.strip().splitlines()[-n:])


def build_demo():
    if not os.path.exists(os.path.join(BUILD, "CMakeCache.txt")):
        py3 = shutil.which("python3") or sys.executable
        r = subprocess.run(
            ["cmake", "-S", os.path.join(REPO, "examples", "posix"),
             "-B", BUILD, f"-DPython3_EXECUTABLE={py3}"],
            capture_output=True, text=True)
        state["log"] = tail(r.stdout + r.stderr)
        if r.returncode != 0:
            return False
    r = subprocess.run(
        ["cmake", "--build", BUILD, "--target", "album_demo", "-j4"],
        capture_output=True, text=True)
    state["log"] = tail(r.stdout + r.stderr)
    return r.returncode == 0


def main():
    if already_running():
        print("album_power already running", flush=True)
        return
    with open(PIDFILE, "w") as f:
        f.write(str(os.getpid()))
    atexit.register(lambda: os.path.exists(PIDFILE) and os.remove(PIDFILE))

    while True:
        serve_until_power_on()
        state["power"] = "building"
        if not build_demo():
            state["power"] = "error"
            continue
        state["power"] = "on"
        print("starting album_demo", flush=True)
        with open(DEMO_OUT, "w") as out:
            demo = subprocess.Popen([BIN], cwd=REPO, stdout=out,
                                    stderr=subprocess.STDOUT,
                                    start_new_session=True)
        demo.wait()
        state["power"] = "off"
        state["log"] = f"album_demo exited rc={demo.returncode}"
        print(state["log"], flush=True)


if __name__ == "__main__":
    main()
