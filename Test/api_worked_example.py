"""Run discovery, history, one send, lookup, a live reply, reading and resume using the public API."""

import argparse
import getpass
import json
from pathlib import Path
import ssl
import sys
import time
import uuid

from wss_client import Account, Client, Conversation, sign_in


def write_json(path, value):
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(json.dumps(value, ensure_ascii=False) + "\n", encoding="utf-8")
    temporary.replace(path)


def data(reply):
    if reply["type"] != "result":
        raise RuntimeError("API error: " + reply["error"]["code"])
    return reply["data"]


def run(args, password):
    context = ssl.create_default_context(cafile=args.ca_file)
    cookie = sign_in(args.base_url, args.user_id, password, context)
    args.state_directory.mkdir(parents=True, exist_ok=True)
    position_file, attempt_file = args.state_directory / "conversation.json", args.state_directory / "attempt.json"
    client = Client(args.base_url, cookie, context)
    try:
        catalog = data(client.command("catalog.list"))
        server = next(row for row in catalog["servers"] if not args.server or row["key"] == args.server)
        selected = next(row for row in server["conversations"] if not args.conversation or row["id"] == args.conversation)
        key, conversation_id = server["key"], selected["id"]
        identity = dict(account=args.user_id, server=key, conversation=conversation_id, kind=selected["kind"])
        print(json.dumps(dict(step="discovery", server=key, conversation=conversation_id)), flush=True)
        unknown = client.command("example.unknown")
        if unknown.get("error", {}).get("code") != "unknown_operation":
            raise RuntimeError("Missing typed unknown-operation result")
        account, conversation = Account("example-account"), Conversation("example-conversation")
        account.apply(data(client.command("account.open", generation=account.generation)))

        def apply_batch(batch):
            if not conversation.apply(batch):
                raise RuntimeError("Conversation batch does not match the selected typed identity")
            write_json(position_file, dict(identity=identity, position=conversation.position, entries=list(conversation.entries.values()),
                                           submissions=list(conversation.submissions.values()), gaps=list(conversation.gaps.values())))
            for entry in batch["entries"]:
                print(json.dumps(dict(step="entry", **entry), ensure_ascii=False), flush=True)

        def next_batch():
            while True:
                envelope = client.events.pop(0) if client.events else client.receive()
                if envelope.get("event") == "account.batch":
                    account.apply(envelope["data"])
                elif envelope.get("event") == "conversation.batch":
                    return envelope["data"]
                else:
                    raise RuntimeError("Unexpected application envelope")

        def open_conversation():
            params = dict(server=key, conversation=conversation_id, generation=conversation.generation)
            if position_file.exists():
                saved = json.loads(position_file.read_text(encoding="utf-8"))
                if saved["identity"] != identity:
                    raise RuntimeError("Saved history belongs to another account or conversation; keep its state directory")
                params["position"] = saved["position"]
                conversation.entries = {row["id"]: row for row in saved["entries"]}
                conversation.submissions = {row["id"]: row for row in saved["submissions"]}
                conversation.gaps = {row["id"]: row for row in saved["gaps"]}
            batch = data(client.command("conversation.open", **params))
            mode = batch["mode"]
            apply_batch(batch)
            while batch["more"]:
                batch = next_batch()
                apply_batch(batch)
            return mode

        def wait_for(text):
            while not any(entry["text"] == text and entry["direction"] == "incoming" for entry in conversation.entries.values()):
                apply_batch(next_batch())

        def read_displayed():
            # This example prints and follows complete batches; background clients must opt out of this write.
            messages = [entry for entry in conversation.entries.values() if entry["kind"] == "message"]
            if messages:
                displayed = max(messages, key=lambda entry: int(entry["id"]))["id"]
                result = data(client.acknowledge_read(key, conversation_id, displayed))
                account.acknowledge(result, account.epoch)
                print(json.dumps(dict(step="read", **result)), flush=True)

        open_conversation()
        if attempt_file.exists():
            attempt = json.loads(attempt_file.read_text(encoding="utf-8"))
            if any(attempt[field] != value for field, value in identity.items()):
                raise RuntimeError("Saved attempt belongs to another conversation; keep its state directory")
        else:
            attempt = dict(identity, id=uuid.uuid4().hex, text=args.text)
            write_json(attempt_file, attempt)  # Commit local recovery identity before the one allowed send.
            data(client.send_submission(key, conversation_id, attempt["id"], attempt["text"]))
        for _ in range(40):
            outcome = data(client.get_submission(key, conversation_id, attempt["id"]))
            if outcome["state"] != "pending" and not outcome["feedback_pending"]:
                break
            time.sleep(.1)
        else:
            raise RuntimeError("Outcome is still pending; keep saved attempt and run again for lookup")
        print(json.dumps(dict(step="lookup", **outcome), ensure_ascii=False), flush=True)
        if outcome["state"] != "sent":
            raise RuntimeError("Keep the saved text for an explicit decision: " + outcome["state"])
        wait_for(args.reply_text)
        read_displayed()
        saved = dict(conversation.position)
        client.close()
        print(json.dumps(dict(step="disconnected", position=saved)), flush=True)
        time.sleep(args.resume_delay)
        client = Client(args.base_url, cookie, context)
        account = Account("example-account-resumed")
        account.apply(data(client.command("account.open", generation=account.generation)))
        mode = open_conversation()
        if args.resume_text:
            wait_for(args.resume_text)
        read_displayed()
        print(json.dumps(dict(step="resumed", mode=mode, position=conversation.position)), flush=True)
    finally:
        client.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base_url")
    parser.add_argument("--user-id", required=True)
    parser.add_argument("--ca-file")
    parser.add_argument("--password-stdin", action="store_true", help="Read one password line from stdin instead of prompting")
    parser.add_argument("--server")
    parser.add_argument("--conversation")
    parser.add_argument("--state-directory", type=Path, required=True)
    parser.add_argument("--text", default="Hello from the API example")
    parser.add_argument("--reply-text", default="Reply to the API example")
    parser.add_argument("--resume-text")
    parser.add_argument("--resume-delay", type=float, default=1)
    args = parser.parse_args()
    run(args, sys.stdin.readline().rstrip("\r\n") if args.password_stdin else getpass.getpass("Password: "))


if __name__ == "__main__":
    main()
