#!/usr/bin/env python3
#
# Spotify for EmulationStation's music.
#
# Runs Spotify Soloist, Spotify's own headless Spotify Connect player, and gives ES the small REST API
# its "spotify" music service reads on 127.0.0.1:3678 (the subset of go-librespot's API that ES uses).
#
#   spotify-bridge.py serve        the service (started by the spotify service script)
#   spotify-bridge.py link         lists your playlists in ES : a one-time Spotify sign-in from another computer
#   spotify-bridge.py status       what the service sees
#
# Soloist itself is downloaded from Spotify on the first start, never shipped. It needs a Soloist API key
# (developer.spotify.com/dashboard/soloist), entered in ES or in spotify.conf, then Batocera picked once
# as the speaker in the Spotify app. Soloist can't list playlists : "link" adds read access to them through
# the Spotify Web API. Without it, ES lists the playlists this device has played.
#
# Only the Python standard library is used.
#

import argparse
import base64
import hashlib
import http.server
import json
import os
import platform
import secrets
import shutil
import signal
import socket
import socketserver
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

PORT = 3678                 # ES's "spotify" service
WS_PORT = 3677              # Soloist's WebSocket API, local only
LINK_PORT = 8898            # Web API sign-in callback
BUILDS_URL = os.environ.get("SOLOIST_BUILDS_URL", "https://soloist-builds.spotifycdn.com")
ACCOUNTS_URL = os.environ.get("SPOTIFY_ACCOUNTS_URL", "https://accounts.spotify.com")
API_URL = os.environ.get("SPOTIFY_API_URL", "https://api.spotify.com/v1")
SCOPES = "playlist-read-private playlist-read-collaborative"
BUILD_MAX_AGE = 60 * 86400  # Soloist builds expire 90 days after their build date : fetch a fresh one before that
RECENT_MAX = 30
MISSING_KEY = ("Spotify needs a Soloist API key: create one at developer.spotify.com/dashboard/soloist, then enter it here "
               "or add SOLOIST_API_KEY=<key> to /userdata/system/configs/spotify/spotify.conf")

LOG_LOCK = threading.Lock()


def log(message):
    with LOG_LOCK:
        print(time.strftime("%Y-%m-%d %H:%M:%S") + " bridge: " + message, flush=True)


# ---------------------------------------------------------------- files

class Files:
    def __init__(self, config_dir, bin_dir, cache_dir):
        self.config_dir = config_dir
        self.bin_dir = bin_dir
        self.cache_dir = cache_dir
        self.conf = os.path.join(config_dir, "spotify.conf")
        self.webapi = os.path.join(config_dir, "webapi.json")
        self.pending = os.path.join(config_dir, "webapi-pending.json")
        self.recent = os.path.join(config_dir, "recent.json")
        self.data = os.path.join(config_dir, "soloist")
        self.data_backup = os.path.join(config_dir, "soloist.backup")
        self.soloist = os.path.join(bin_dir, "soloist")
        for d in (config_dir, bin_dir, cache_dir, self.data):
            os.makedirs(d, exist_ok=True)

    def read_conf(self):
        values = {}
        try:
            with open(self.conf) as f:
                for line in f:
                    line = line.strip()
                    if line and not line.startswith("#") and "=" in line:
                        key, value = line.split("=", 1)
                        values[key.strip()] = value.strip().strip('"').strip("'")
        except FileNotFoundError:
            pass
        return values

    # Soloist keeps the Spotify session in its data directory. These files only mean "a Soloist is running".
    RUNTIME_FILES = ("soloist.pid", "ws.addr", "ws.port")

    def session_files(self, directory):
        found = []
        for root, _, names in os.walk(directory):
            for name in names:
                if name not in self.RUNTIME_FILES:
                    found.append(os.path.relpath(os.path.join(root, name), directory))
        return sorted(found)

    # Nothing runs Soloist when this is called, so any pid / address file is left over from a power cut
    def clear_runtime_files(self):
        for name in self.RUNTIME_FILES:
            try:
                os.remove(os.path.join(self.data, name))
                log("removed stale %s" % name)
            except OSError:
                pass

    # A copy of the session taken once the account is connected, put back if the data directory comes up empty
    def backup_session(self):
        try:
            if not self.session_files(self.data):
                return
            tmp = self.data_backup + ".new"
            shutil.rmtree(tmp, ignore_errors=True)
            shutil.copytree(self.data, tmp, ignore=shutil.ignore_patterns(*self.RUNTIME_FILES))
            shutil.rmtree(self.data_backup, ignore_errors=True)
            os.rename(tmp, self.data_backup)
            log("saved a copy of the Spotify session")
        except OSError as e:
            log("could not save the Spotify session: %s" % e)

    def restore_session(self):
        if self.session_files(self.data) or not os.path.isdir(self.data_backup):
            return
        try:
            shutil.copytree(self.data_backup, self.data, dirs_exist_ok=True)
            log("the Spotify session was missing, put the saved copy back")
        except OSError as e:
            log("could not put the saved Spotify session back: %s" % e)

    def write_conf(self, key, value):
        lines, found = [], False
        try:
            with open(self.conf) as f:
                for line in f:
                    if line.split("=", 1)[0].strip() == key:
                        lines.append(key + "=" + value + "\n")
                        found = True
                    else:
                        lines.append(line if line.endswith("\n") else line + "\n")
        except FileNotFoundError:
            lines.append("# Spotify service for EmulationStation\n")
        if not found:
            lines.append(key + "=" + value + "\n")
        write_private(self.conf, "".join(lines))

    def read_json(self, path, default):
        try:
            with open(path) as f:
                return json.load(f)
        except (OSError, ValueError):
            return default

    def write_json(self, path, value):
        write_private(path, json.dumps(value, indent=1))


def write_private(path, text):
    tmp = path + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(text)
    os.replace(tmp, path)


# ---------------------------------------------------------------- websocket client (RFC 6455, client side)

class WebSocket:
    def __init__(self, host, port, timeout=5):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.pending = b""
        self.send_lock = threading.Lock()

        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall(("GET / HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                           "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n" % (host, port, key)).encode())

        while b"\r\n\r\n" not in self.pending:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("closed during the handshake")
            self.pending += chunk
        head, self.pending = self.pending.split(b"\r\n\r\n", 1)
        status = head.split(b"\r\n", 1)[0].split(b" ")
        if len(status) < 2 or status[1] != b"101":
            raise ConnectionError("handshake refused: " + head.split(b"\r\n", 1)[0].decode(errors="replace"))
        self.sock.settimeout(None)

    def _read(self, count):
        while len(self.pending) < count:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("closed")
            self.pending += chunk
        data, self.pending = self.pending[:count], self.pending[count:]
        return data

    def send(self, payload, opcode=1):
        if isinstance(payload, str):
            payload = payload.encode()
        size = len(payload)
        header = bytes([0x80 | opcode])
        if size < 126:
            header += bytes([0x80 | size])
        elif size < 65536:
            header += bytes([0x80 | 126]) + struct.pack("!H", size)
        else:
            header += bytes([0x80 | 127]) + struct.pack("!Q", size)
        mask = os.urandom(4)
        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        with self.send_lock:
            self.sock.sendall(header + mask + masked)

    def recv(self):
        message = b""
        while True:
            first, second = self._read(2)
            opcode = first & 0x0F
            size = second & 0x7F
            if size == 126:
                size = struct.unpack("!H", self._read(2))[0]
            elif size == 127:
                size = struct.unpack("!Q", self._read(8))[0]
            mask = self._read(4) if second & 0x80 else None
            data = self._read(size)
            if mask:
                data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))

            if opcode == 8:
                raise ConnectionError("closed by Soloist")
            if opcode == 9:
                self.send(data, 10)
                continue
            if opcode == 10:
                continue

            message += data
            if first & 0x80:
                return message.decode("utf-8", "replace")

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


# ---------------------------------------------------------------- Soloist entities

def entity_name(entity):
    try:
        return entity["decorations"]["identity"]["name"] or ""
    except (KeyError, TypeError):
        return ""


def entity_cover(entity):
    try:
        covers = entity["decorations"]["visual_identity"]["cover"]
    except (KeyError, TypeError):
        return ""
    by_size = {c.get("size"): c.get("url") for c in covers if isinstance(c, dict) and c.get("url")}
    for size in ("default", "large", "small", "xlarge"):
        if by_size.get(size):
            return by_size[size]
    return next(iter(by_size.values()), "")


def playlist_image(images):
    # Web API images come largest first (640, 300, 60 for a mosaic) : the menus want about 300
    images = [i for i in images or [] if isinstance(i, dict) and i.get("url")]
    sized = sorted((i for i in images if i.get("width")), key=lambda i: i["width"])
    for image in sized:
        if image["width"] >= 200:
            return image["url"]
    return sized[-1]["url"] if sized else (images[0]["url"] if images else "")


def entity_track(entity, position=0):
    if not isinstance(entity, dict) or not entity.get("uri"):
        return None
    decorations = entity.get("decorations") or {}
    artists = [entity_name(c.get("entity")) for c in decorations.get("creators") or [] if isinstance(c, dict)]
    parent = (decorations.get("parent") or {}).get("entity") or {}
    duration = (decorations.get("playback") or {}).get("duration_ms") or 0
    return {
        "uri": entity["uri"],
        "name": entity_name(entity),
        "artist_names": [a for a in artists if a],
        "album_name": entity_name(parent),
        "album_cover_url": entity_cover(entity) or entity_cover(parent),
        "position": int(position),
        "duration": int(duration),
    }


# ---------------------------------------------------------------- Soloist process

def soloist_arch():
    machine = platform.machine().lower()
    return {"x86_64": "x86_64", "amd64": "x86_64", "aarch64": "arm64", "arm64": "arm64",
            "armv7l": "arm32", "armv8l": "arm32"}.get(machine)


class Soloist:
    def __init__(self, files):
        self.files = files
        self.proc = None
        self.running = False
        self.error = ""
        self.error_asks_key = False
        self.downloading = False
        self.wake = threading.Event()
        self.stopping = False
        self.quick_failures = 0
        self.started = time.time()

    def api_key(self):
        return self.files.read_conf().get("SOLOIST_API_KEY", "")

    def device_name(self):
        return self.files.read_conf().get("DEVICE_NAME", "") or "Batocera"

    def download(self):
        arch = soloist_arch()
        if arch is None:
            self.error = "Spotify has no Soloist player for this device (%s)." % platform.machine()
            return False

        url = "%s/soloist_release_%s.tar.gz" % (BUILDS_URL, arch)
        log("downloading " + url)
        self.downloading = True
        try:
            with tempfile.TemporaryDirectory(dir=self.files.bin_dir) as tmp:
                archive = os.path.join(tmp, "soloist.tar.gz")
                with urllib.request.urlopen(url, timeout=60) as response, open(archive, "wb") as out:
                    while True:
                        chunk = response.read(65536)
                        if not chunk:
                            break
                        out.write(chunk)

                # Only the player itself is taken out of the archive
                with tarfile.open(archive) as tar:
                    member = next((m for m in tar.getmembers() if m.isfile() and os.path.basename(m.name) == "soloist"), None)
                    if member is None:
                        raise ValueError("no soloist file in the archive")
                    source = tar.extractfile(member)
                    target = os.path.join(tmp, "soloist")
                    with open(target, "wb") as out:
                        out.write(source.read())

                os.chmod(target, 0o755)
                os.replace(target, self.files.soloist)
            log("Soloist downloaded")
            return True
        except Exception as e:
            self.error = "Couldn't download Spotify's player: %s" % e
            log(self.error)
            return False
        finally:
            self.downloading = False

    def ensure_binary(self):
        if os.access(self.files.soloist, os.X_OK):
            if time.time() - os.path.getmtime(self.files.soloist) > BUILD_MAX_AGE:
                self.download()  # the old build stays if this fails
            return True
        return self.download()

    def restart(self):
        self.quick_failures = 0
        self.error = ""
        self.error_asks_key = False
        self.wake.set()
        proc = self.proc
        if proc is not None and proc.poll() is None:
            proc.terminate()

    def stop(self):
        self.stopping = True
        self.wake.set()
        proc = self.proc
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(5)
            except subprocess.TimeoutExpired:
                proc.kill()

    def wait_for_network(self):
        waited = 0
        while not self.stopping and waited < 90:
            try:
                socket.create_connection(("accounts.spotify.com", 443), 5).close()
                break
            except OSError:
                waited += 3
                time.sleep(3)
        if waited:
            log("waited %d s for the network" % waited)

    def run(self):
        while not self.stopping:
            self.wake.clear()
            key = self.api_key()
            if not key:
                self.error = MISSING_KEY
                self.error_asks_key = True
                self.wake.wait(5)
                continue
            if self.error == MISSING_KEY:
                self.error = ""
                self.error_asks_key = False

            if not self.ensure_binary():
                self.wake.wait(60)
                continue

            # Soloist restores the session through Spotify : wait for the network (at most 90 s)
            self.wait_for_network()
            if self.stopping:
                break

            self.files.clear_runtime_files()
            self.files.restore_session()
            log("Spotify session files at start: %s" % (", ".join(self.files.session_files(self.files.data)) or "none"))

            env = dict(os.environ)
            env.setdefault("XDG_RUNTIME_DIR", "/var/run")  # Batocera's PipeWire and PulseAudio sockets
            command = [self.files.soloist, "--device-name", self.device_name(), "--api-key", key,
                       "--data-dir", self.files.data, "--cache-dir", self.files.cache_dir, "--cache-size", "300",
                       "--ws", "127.0.0.1:%d" % WS_PORT]

            log("starting Soloist as \"%s\"" % self.device_name())
            started = time.time()
            self.started = started
            self.proc = subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL, stdout=sys.stdout, stderr=subprocess.STDOUT)
            self.running = True
            code = self.proc.wait()
            self.running = False
            if self.stopping:
                break

            if code == 10:
                log("this Soloist build expired, getting a new one")
                try:
                    os.remove(self.files.soloist)
                except OSError:
                    pass
                continue

            # Quick exits in a row : most likely a key Spotify doesn't accept
            if time.time() - started < 15:
                self.quick_failures += 1
            else:
                self.quick_failures = 0
            if self.quick_failures >= 3:
                self.error = "Spotify's player keeps stopping (code %d). Check the Soloist API key, or see /userdata/system/logs/spotify.log." % code
                self.error_asks_key = True
                log(self.error)
                self.wake.wait(60)
                continue

            log("Soloist stopped (code %d), starting it again in 10s" % code)
            self.wake.wait(10)


# ---------------------------------------------------------------- Soloist state, through its WebSocket API

class Player:
    def __init__(self, files, soloist):
        self.files = files
        self.soloist = soloist
        self.lock = threading.Lock()
        self.ws = None
        self.connected = False
        self.auth = {}
        self.state = {}
        self.queue = {}
        self.stopping = False

    def send(self, command, **args):
        ws = self.ws
        if ws is None:
            return False
        message = {"type": "command", "command": command}
        message.update(args)
        try:
            ws.send(json.dumps(message))
            return True
        except OSError:
            return False

    def logged_in(self):
        with self.lock:
            return self.connected and bool(self.auth.get("logged_in"))

    def run(self):
        while not self.stopping:
            if not self.soloist.running:
                self.connected = False
                time.sleep(0.5)
                continue
            try:
                ws = WebSocket("127.0.0.1", WS_PORT)
            except OSError:
                time.sleep(1)
                continue

            log("connected to Soloist")
            self.soloist.error = ""
            self.soloist.error_asks_key = False
            self.ws = ws
            with self.lock:
                self.connected = True
            poller = threading.Thread(target=self.poll, args=(ws,), daemon=True)
            poller.start()
            try:
                while True:
                    self.handle(json.loads(ws.recv()))
            except (OSError, ValueError) as e:
                log("Soloist connection ended: %s" % e)
            self.ws = None
            ws.close()
            with self.lock:
                self.connected = False
                self.auth = {}
            time.sleep(1)

    # The events keep the state current : this only covers a missed one
    def poll(self, ws):
        while self.ws is ws:
            if self.logged_in():
                self.send("get_state")
                self.send("get_queue", limit=20)
            else:
                self.send("get_auth_state")
            for _ in range(10):
                if self.ws is not ws:
                    return
                time.sleep(0.5)

    def handle(self, message):
        kind = message.get("type")
        body = message.get("state") if isinstance(message.get("state"), dict) else message
        with self.lock:
            if kind == "auth_state":
                was_logged_in = self.auth.get("logged_in")
                self.auth = body
                if body.get("logged_in") and not was_logged_in:
                    log("Spotify account connected (%d s after Soloist started)" % (time.time() - self.soloist.started))
                    self.send("get_state")
                    threading.Timer(15, self.files.backup_session).start()
            elif kind == "playback_state":
                self.state = dict(body)
            elif kind == "track_changed":
                self.state["item"] = body.get("item")
            elif kind == "playback_changed":
                self.state["status"] = body.get("status")
            elif kind == "context_changed":
                self.state["context"] = body.get("context")
            elif kind == "volume_changed":
                self.state["volume"] = body.get("volume")
            elif kind == "position_sync":
                self.state["position"] = body.get("position")
            elif kind == "queue_changed":
                self.queue = body
            elif kind == "error":
                log("Soloist: " + str(body.get("message")))
            context = self.state.get("context")

        if kind in ("playback_state", "context_changed"):
            self.remember(context)
        if kind == "track_changed":
            self.send("get_state")

    # The playlists list without a Web API sign-in : what this device has played
    def remember(self, context):
        if not isinstance(context, dict) or not str(context.get("uri", "")).startswith("spotify:"):
            return
        uri = context["uri"]
        name = entity_name(context)
        if not name or ":track:" in uri:
            return
        recent = self.files.read_json(self.files.recent, [])
        if recent and recent[0].get("uri") == uri and recent[0].get("name") == name:
            return
        recent = [r for r in recent if r.get("uri") != uri]
        recent.insert(0, {"uri": uri, "name": name, "image_url": entity_cover(context)})
        self.files.write_json(self.files.recent, recent[:RECENT_MAX])

    def snapshot(self):
        with self.lock:
            return dict(self.state), dict(self.queue), self.state.get("is_active", self.auth.get("is_active"))

    def position(self, state):
        position = state.get("position") or {}
        ms = position.get("position_ms") or 0
        if state.get("status") == "playing" and position.get("timestamp_ms"):
            ms += max(0, time.time() * 1000 - position["timestamp_ms"]) * (position.get("speed") or 0)
        duration = ((state.get("item") or {}).get("decorations") or {}).get("playback", {}).get("duration_ms") or 0
        return min(ms, duration) if duration else ms

    def play(self, uri=None):
        _, _, active = self.snapshot()
        if not active:
            self.send("activate")
        if uri:
            self.send("play", uri=uri)
        else:
            self.send("play")


# ---------------------------------------------------------------- Spotify Web API, for the playlists

class WebApi:
    def __init__(self, files):
        self.files = files
        self.lock = threading.Lock()
        self.cache = None
        self.cache_time = 0
        self.error = ""

    def linked(self):
        return bool(self.files.read_json(self.files.webapi, {}).get("refresh_token"))

    def display_name(self):
        return self.files.read_json(self.files.webapi, {}).get("display_name", "")

    def token(self):
        data = self.files.read_json(self.files.webapi, {})
        if not data.get("refresh_token"):
            return None
        if data.get("access_token") and data.get("expires_at", 0) > time.time() + 60:
            return data["access_token"]

        reply = token_request({"grant_type": "refresh_token", "refresh_token": data["refresh_token"],
                               "client_id": data["client_id"]})
        data["access_token"] = reply["access_token"]
        data["expires_at"] = time.time() + reply.get("expires_in", 3600)
        if reply.get("refresh_token"):
            data["refresh_token"] = reply["refresh_token"]
        self.files.write_json(self.files.webapi, data)
        return data["access_token"]

    def get(self, path):
        token = self.token()
        request = urllib.request.Request(path if path.startswith("http") else API_URL + path,
                                         headers={"Authorization": "Bearer " + token})
        with urllib.request.urlopen(request, timeout=15) as response:
            return json.load(response)

    def playlists(self):
        with self.lock:
            if self.cache is not None and time.time() - self.cache_time < 300:
                return self.cache

            items, url = [], "/me/playlists?limit=50"
            while url and len(items) < 500:
                page = self.get(url)
                for p in page.get("items") or []:
                    if not isinstance(p, dict) or not p.get("uri"):
                        continue
                    # February 2026 : "tracks" became "items" in the playlist objects
                    counts = p.get("items") if isinstance(p.get("items"), dict) else p.get("tracks") or {}
                    items.append({
                        "uri": p["uri"],
                        "name": p.get("name") or "",
                        "owner_username": (p.get("owner") or {}).get("display_name") or (p.get("owner") or {}).get("id") or "",
                        "length": counts.get("total") or 0,
                        "image_url": playlist_image(p.get("images")),
                    })
                url = page.get("next")

            self.cache, self.cache_time = items, time.time()
            return items


def token_request(fields):
    request = urllib.request.Request(ACCOUNTS_URL + "/api/token", data=urllib.parse.urlencode(fields).encode(),
                                     headers={"Content-Type": "application/x-www-form-urlencoded"})
    try:
        with urllib.request.urlopen(request, timeout=15) as response:
            return json.load(response)
    except urllib.error.HTTPError as e:
        raise RuntimeError("Spotify refused the sign-in: %s" % e.read().decode(errors="replace")) from None


# ---------------------------------------------------------------- the REST API ES reads

class Bridge:
    def __init__(self, files):
        self.files = files
        self.soloist = Soloist(files)
        self.player = Player(files, self.soloist)
        self.webapi = WebApi(files)

    def status(self):
        if not self.player.logged_in():
            return None
        state, _, active = self.player.snapshot()
        item = state.get("item")
        status = state.get("status") or "idle"
        context = state.get("context") or {}
        result = {
            "username": self.webapi.display_name() or "Spotify",
            "device_name": self.soloist.device_name(),
            "device_type": "GAME_CONSOLE",
            "paused": status == "paused",
            "stopped": status == "idle" or not item,
            "buffering": status == "buffering",
            "context_uri": context.get("uri", "") if isinstance(context, dict) else "",
            "context_name": entity_name(context),
            "track": entity_track(item, self.player.position(state)),
            "active": bool(active),
        }
        # ES lowers the volume set from the Spotify app by a share of it : leave it out until Soloist tells it
        if isinstance(state.get("volume"), (int, float)):
            result["volume"] = int(state["volume"])
            result["volume_steps"] = 100
        return result

    def queue(self, count):
        state, queue, _ = self.player.snapshot()
        upcoming = queue.get("upcoming") or []
        tracks = []
        for entry in upcoming[:count]:
            track = entity_track((entry or {}).get("item"))
            if track:
                tracks.append({"uri": track["uri"], "uid": entry.get("uid", ""), "provider": entry.get("source", ""), "track": track})
        return {"prev_tracks": [], "track": entity_track(state.get("item"), self.player.position(state)), "next_tracks": tracks}

    def playlists(self, limit, offset):
        items = None
        if self.webapi.linked():
            try:
                items = self.webapi.playlists()
                self.webapi.error = ""
            except Exception as e:
                self.webapi.error = str(e)
                log("playlists: %s" % e)
        if items is None:
            items = [{"uri": r["uri"], "name": r["name"], "owner_username": "played on this device", "length": 0,
                      "image_url": r.get("image_url", "")} for r in self.files.read_json(self.files.recent, [])]
        return {"items": items[offset:offset + limit], "total": len(items)}

    def pairing(self):
        if self.player.logged_in():
            return None
        if self.soloist.error and (self.soloist.error_asks_key or not self.soloist.running):
            answer = {"error": self.soloist.error}
            if self.soloist.error_asks_key:
                answer["fields"] = ["soloist_api_key"]
            return answer
        if self.soloist.downloading or not self.player.connected:
            return None
        return {"url": "Open Spotify on your phone, tap the speaker icon and pick %s" % self.soloist.device_name(), "code": ""}

    def set_fields(self, fields):
        key = str(fields.get("soloist_api_key", "")).strip()
        if key:
            self.files.write_conf("SOLOIST_API_KEY", key)
            log("Soloist API key saved")
            self.soloist.restart()

    def skip_to(self, uri):
        _, queue, _ = self.player.snapshot()
        upcoming = [((e or {}).get("item") or {}).get("uri") for e in queue.get("upcoming") or []]
        steps = upcoming.index(uri) + 1 if uri in upcoming else 1
        for _ in range(steps):
            self.player.send("skip_next")


class Handler(http.server.BaseHTTPRequestHandler):
    bridge = None

    def log_message(self, *args):
        pass

    def reply(self, value, code=200):
        if value is None:
            self.send_response(204)
            self.end_headers()
            return
        body = json.dumps(value).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        url = urllib.parse.urlparse(self.path)
        query = urllib.parse.parse_qs(url.query)
        number = lambda name, default: int(query.get(name, [default])[0])
        bridge = self.bridge

        if url.path == "/status":
            self.reply(bridge.status())
        elif url.path == "/player/queue":
            self.reply(bridge.queue(number("count", 20)))
        elif url.path == "/library/playlists":
            self.reply(bridge.playlists(number("limit", 50), number("offset", 0)))
        elif url.path == "/auth/code":
            self.reply(bridge.pairing())
        elif url.path == "/health":
            self.reply({"soloist_running": bridge.soloist.running, "connected": bridge.player.connected,
                        "logged_in": bridge.player.logged_in(), "error": bridge.soloist.error,
                        "playlists_linked": bridge.webapi.linked(), "playlists_error": bridge.webapi.error})
        else:
            self.reply({"error": "not found"}, 404)

    def do_POST(self):
        size = int(self.headers.get("Content-Length") or 0)
        try:
            body = json.loads(self.rfile.read(size) or b"{}") if size else {}
        except ValueError:
            body = {}
        if not isinstance(body, dict):
            body = {}
        path = urllib.parse.urlparse(self.path).path
        bridge, player = self.bridge, self.bridge.player

        if path == "/auth/fields":
            bridge.set_fields(body)
            return self.reply({})

        if not player.logged_in():
            return self.reply({"error": "not logged in"}, 409)

        if path == "/player/play":
            player.play(body.get("uri") or None)
        elif path == "/player/resume":
            player.play()
        elif path == "/player/pause":
            player.send("pause")
        elif path == "/player/playpause":
            state, _, _ = player.snapshot()
            player.send("pause") if state.get("status") == "playing" else player.play()
        elif path == "/player/next":
            bridge.skip_to(body["uri"]) if body.get("uri") else player.send("skip_next")
        elif path == "/player/prev":
            player.send("skip_prev")
        elif path == "/player/volume":
            player.send("set_volume", volume=max(0, min(100, int(body.get("volume", 0)))))
        elif path == "/player/seek":
            player.send("seek", position_ms=max(0, int(body.get("position", 0))))
        else:
            return self.reply({"error": "not found"}, 404)
        self.reply({})


class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def serve(files):
    bridge = Bridge(files)
    Handler.bridge = bridge
    server = Server(("127.0.0.1", PORT), Handler)

    def shutdown(*_):
        log("stopping")
        bridge.player.stopping = True
        bridge.soloist.stop()
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, shutdown)
    signal.signal(signal.SIGINT, shutdown)

    threading.Thread(target=bridge.soloist.run, daemon=True).start()
    threading.Thread(target=bridge.player.run, daemon=True).start()
    log("listening on 127.0.0.1:%d" % PORT)
    server.serve_forever()
    bridge.soloist.stop()


# ---------------------------------------------------------------- one-time Web API sign-in

def link(files, client_id, redirect_url):
    redirect_uri = "http://127.0.0.1:%d/callback" % LINK_PORT

    if redirect_url:
        pending = files.read_json(files.pending, {})
        if not pending.get("verifier"):
            sys.exit("Run \"link\" without an address first.")
        finish_link(files, pending, redirect_uri, redirect_url)
        return

    conf = files.read_conf()
    client_id = client_id or conf.get("WEBAPI_CLIENT_ID", "")
    if not client_id:
        sys.exit("Give the Client ID of your Spotify app: link --client-id <id>\n"
                 "Create the app at developer.spotify.com/dashboard with the redirect URI " + redirect_uri)
    files.write_conf("WEBAPI_CLIENT_ID", client_id)

    verifier = secrets.token_urlsafe(64)
    challenge = base64.urlsafe_b64encode(hashlib.sha256(verifier.encode()).digest()).decode().rstrip("=")
    state = secrets.token_urlsafe(16)
    pending = {"client_id": client_id, "verifier": verifier, "state": state}
    files.write_json(files.pending, pending)

    url = ACCOUNTS_URL + "/authorize?" + urllib.parse.urlencode({
        "client_id": client_id, "response_type": "code", "redirect_uri": redirect_uri,
        "code_challenge_method": "S256", "code_challenge": challenge, "state": state, "scope": SCOPES})

    print("\nOpen this address in a browser on the computer you connected from, and allow access:\n\n" + url + "\n")
    print("Waiting for Spotify... (Ctrl+C to stop)")
    print("If the browser can't reach 127.0.0.1:%d, copy the address it ends on and run this same link command" % LINK_PORT)
    print("again with --url '<that address>' in place of --client-id.\n")

    done = threading.Event()

    class Callback(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_GET(self):
            if not self.path.startswith("/callback"):
                self.send_response(404)
                self.end_headers()
                return
            try:
                name = finish_link(files, pending, redirect_uri, "http://127.0.0.1" + self.path)
                text = "Done: EmulationStation can list the playlists of %s. You can close this tab." % name
                code = 200
            except (RuntimeError, OSError) as e:
                text, code = "Linking failed: %s" % e, 400
            body = ("<!DOCTYPE html><meta charset=utf-8><title>Spotify</title><p style='font:20px sans-serif'>%s</p>"
                    % text.replace("<", "&lt;")).encode()
            self.send_response(code)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            if code == 200:
                done.set()

    server = Server(("127.0.0.1", LINK_PORT), Callback)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        while not done.wait(0.5):
            pass
    except KeyboardInterrupt:
        print()
    finally:
        server.shutdown()


def finish_link(files, pending, redirect_uri, redirect_url):
    query = urllib.parse.parse_qs(urllib.parse.urlparse(redirect_url).query)
    if "error" in query:
        raise RuntimeError(query["error"][0])
    if query.get("state", [""])[0] != pending["state"]:
        raise RuntimeError("this address is from another sign-in, run link again")
    code = query.get("code", [""])[0]
    if not code:
        raise RuntimeError("no code in this address")

    reply = token_request({"grant_type": "authorization_code", "code": code, "redirect_uri": redirect_uri,
                           "client_id": pending["client_id"], "code_verifier": pending["verifier"]})
    data = {"client_id": pending["client_id"], "refresh_token": reply["refresh_token"],
            "access_token": reply["access_token"], "expires_at": time.time() + reply.get("expires_in", 3600)}
    files.write_json(files.webapi, data)
    try:
        os.remove(files.pending)
    except OSError:
        pass

    name = ""
    try:
        name = WebApi(files).get("/me").get("display_name") or ""
    except Exception as e:
        log("couldn't read the account name: %s" % e)
    data["display_name"] = name
    files.write_json(files.webapi, data)
    print("Linked%s. ES now lists your playlists." % (" as " + name if name else ""))
    return name or "your account"


# ---------------------------------------------------------------- main

def main():
    parser = argparse.ArgumentParser(description="Spotify Soloist for EmulationStation")
    parser.add_argument("action", choices=["serve", "link", "status"])
    parser.add_argument("--config-dir", default="/userdata/system/configs/spotify")
    parser.add_argument("--bin-dir", default="/userdata/system/spotify")
    parser.add_argument("--cache-dir", default="/userdata/system/cache/spotify")
    parser.add_argument("--client-id", default="")
    parser.add_argument("--url", default="", help="link : the address the browser ended on")
    args = parser.parse_args()
    sys.stdout.reconfigure(line_buffering=True)

    files = Files(args.config_dir, args.bin_dir, args.cache_dir)
    if args.action == "serve":
        serve(files)
    elif args.action == "link":
        try:
            link(files, args.client_id, args.url)
        except RuntimeError as e:
            sys.exit(str(e))
    else:
        try:
            with urllib.request.urlopen("http://127.0.0.1:%d/health" % PORT, timeout=3) as r:
                print(json.dumps(json.load(r), indent=1))
        except OSError:
            print("The Spotify service isn't running.")


if __name__ == "__main__":
    main()
