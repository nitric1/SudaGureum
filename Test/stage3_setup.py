"""Verify local single-account initialization using isolated User.db files."""

import argparse
import base64
from contextlib import closing
from concurrent.futures import ThreadPoolExecutor
import hashlib
from pathlib import Path
import sqlite3
import subprocess
import tempfile

from stage1_integration import check, config_text, write_config


PASSWORD = "a + space and Unicode \uad6c\ub984"


def accounts(directory):
    with closing(sqlite3.connect(directory / "data" / "User.db")) as db:
        return db.execute("SELECT userId, passwordHash FROM User").fetchall()


def verifies(password, stored):
    _, kind, parameter, salt, digest = stored.split("$")
    check(kind == "s1", "Unexpected stored hash format")
    parameter = int(parameter, 16)
    derived = hashlib.scrypt(password.encode(), salt=base64.b64decode(salt),
                             n=1 << (parameter >> 16), r=(parameter >> 8) & 255,
                             p=parameter & 255, dklen=64)
    return derived == base64.b64decode(digest)


def setup(executable, directory, text):
    return subprocess.run([str(executable), "--config", str(directory / "test.conf"), "--setup-account"],
                          cwd=directory, input=text.encode(), capture_output=True, timeout=15)


def setup_cases(executable, directory):
    values = config_text(directory, 1, False, "Collector", "#test")
    del values["web_path"]  # Initial account setup must not depend on deployed web resources.
    write_config(directory / "test.conf", values)
    for text in ("\n\n", "first\nsecond\n", "", "one\n", ("\uad6c" * 1366 + "\n") * 2):
        result = setup(executable, directory, text)
        check(result.returncode != 0 and not accounts(directory), repr(result))
        check(text.strip().encode() not in result.stdout if text.strip() else True, "Password was echoed")
    write_config(directory / "test.conf", dict(values, user_id="\uad6c" * 86))
    result = setup(executable, directory, PASSWORD + "\n" + PASSWORD + "\n")
    check(result.returncode != 0 and b"user_id" in result.stderr and not accounts(directory), "Oversized user ID was stored")
    write_config(directory / "test.conf", values)
    result = setup(executable, directory, PASSWORD + "\n" + PASSWORD + "\n")
    check(result.returncode == 0, repr(result))
    initial = accounts(directory)
    check(len(initial) == 1 and initial[0][0] == values["user_id"], repr(initial))
    check(verifies(PASSWORD, initial[0][1]) and not verifies("wrong", initial[0][1]), "Wrong stored password")
    for text in ("", "replacement\nreplacement\n"):
        result = setup(executable, directory, text)
        check(result.returncode == 0 and accounts(directory) == initial, "Repeat setup overwrote account")
    values["user_id"] = "another owner"
    write_config(directory / "test.conf", values)
    check(setup(executable, directory, "").returncode == 0 and accounts(directory) == initial,
          "A different configuration created a second account")
    print("PASS: empty/mismatch/EOF retries, secret input, persistent hash, repeat and different-user setup")


def concurrent_case(executable, directory, *, existing_schema):
    write_config(directory / "test.conf", config_text(directory, 1, False, "Collector", "#test"))
    if existing_schema:
        setup(executable, directory, "\n\n")  # Initialize an empty schema.
    with ThreadPoolExecutor(max_workers=4) as executor:
        results = list(executor.map(lambda _: setup(executable, directory, PASSWORD + "\n" + PASSWORD + "\n"), range(4)))
    check(all(result.returncode == 0 for result in results), repr(results))
    stored = accounts(directory)
    check(len(stored) == 1 and verifies(PASSWORD, stored[0][1]), "Concurrent setup created duplicate accounts")
    print(f"PASS: concurrent setup preserves one account (existing schema: {existing_schema})")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    args = parser.parse_args()
    executable = args.executable.resolve()
    with tempfile.TemporaryDirectory(prefix="sudagureum-account-") as temporary:
        root = Path(temporary)
        retry = root / "retry"
        retry.mkdir()
        setup_cases(executable, retry)
        for name, existing_schema in (("new", False), ("initialized", True)):
            directory = root / name
            directory.mkdir()
            concurrent_case(executable, directory, existing_schema=existing_schema)


if __name__ == "__main__":
    main()
