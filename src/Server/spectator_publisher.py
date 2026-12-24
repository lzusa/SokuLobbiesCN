"""Native-service publication controller, independent of transport generations."""
import ipaddress
import json
import socket
import time
import urllib.error
import urllib.parse
import urllib.request


def publish_next(hub):
    if not hub.publish_konni_url:
        return False
    now = time.monotonic()
    with hub.lock:
        if now < max(hub._konni_publish_after, hub._recover_until):
            return False
        # Publication is server policy. The legacy client flag only describes
        # client-side registration and must not disable managed publication.
        chosen = min((game for game in hub.games.values() if game.get("listed") and
                       game.get("session") and
                       game["session"].available and now >= game.get("publish_check_after", 0) and
                       (not (hub.player_log or hub.geo_tool) or
                        ("host_country" in game and "client_country" in game)) and
                       now - game.get("discovered", now) >= 3),
                     key=lambda game: game.get("publish_check_after", 0), default=None)
        if not chosen:
            return False
        game, session = chosen, chosen["session"]
        flow = game["publication_key"]
        game["publish_check_after"] = now + 30
        hub._konni_publish_after = now + 1
    try:
        hostname = urllib.parse.urlsplit(hub.publish_konni_url).hostname
        addresses = socket.getaddrinfo(hostname, None, socket.AF_UNSPEC, socket.SOCK_DGRAM)
        with hub.lock:
            hub.konni_probe_ips = {item[4][0] for item in addresses
                                   if hub.allow_private_targets or ipaddress.ip_address(item[4][0]).is_global}
            if (not any(current is game for current in hub.games.values()) or
                    game.get("session") is not session or not game.get("listed")):
                return True
            parent = getattr(session, "upstream_target", None)
            record = hub.publications.get("publish", flow)
            if parent and parent[1] in hub.konni_probe_ips:
                if not record:
                    hub.publications.claim(flow, dict(state="inherited", parent=list(parent), time=time.time()))
                return True
        # For adopting another registrar's stream, message is NOT identity.
        visible = hub._konni_visible_entry(game, session, require_message=False)
        if visible:
            record = record or {}
            record.update(state="confirmed", endpoint=visible["ip"], checked=time.time())
            hub.publications.put("publish", flow, record)
            return True
        if record:
            # Pending, unknown and disappeared records are never blindly PUT again.
            return True
        with hub.lock:
            if (not any(current is game for current in hub.games.values()) or
                    game.get("session") is not session or not game.get("listed")):
                return True
            if hub.konni_max_sessions:
                # Keep uncertain submissions reserved for the lifetime of the
                # match. A delayed callback can otherwise exceed the cap.
                reserved = 0
                for current in hub.games.values():
                    publication = hub.publications.get("publish", current["publication_key"])
                    if (getattr(current.get("session"), "konni_children", 0) or
                            (publication and publication.get("payload"))):
                        reserved += 1
                if reserved >= hub.konni_max_sessions:
                    return True
            message = game.get("message")
            if not message:
                return True
            payload = dict(host=hub.public_ip, port=game["port"],
                           profile_name=hub._native_profile_name(session, game["host_name"]), message=message,
                           host_country=game.get("host_country", ""),
                           client_country=game.get("client_country", ""),
                           host_uid=game.get("host_uid", 0),
                           client_uid=game.get("client_uid", 0))
            record = dict(state="submitting", payload=payload, time=time.time())
            # Persist BEFORE network I/O. Crash or lost response must not trigger a second request.
            if not hub.publications.claim(flow, record):
                return True
        request = urllib.request.Request(hub.publish_konni_url, data=json.dumps(payload, ensure_ascii=False).encode("utf-8"),
                                         method="PUT", headers={"Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(request, timeout=20) as response:
                body = response.read(4096)
                accepted = 200 <= response.getcode() < 300 and not body.strip()
            record["state"] = "accepted" if accepted else "unknown"
        except (OSError, ValueError, urllib.error.URLError) as error:
            record.update(state="unknown", error=str(error)[:300])
        hub.publications.put("publish", flow, record)
        print("Konni publication flow={} state={} endpoint={}:{}".format(flow, record["state"], payload["host"], payload["port"]), flush=True)
    except (OSError, ValueError, urllib.error.URLError) as error:
        print("Konni reconciliation deferred flow={} error={}".format(flow, error), flush=True)
    return True
