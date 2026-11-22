"""Check ID-based message pages against an existing mixed SQLite archive."""

import argparse
from contextlib import closing
import json
from pathlib import Path
import sqlite3
import subprocess
import tempfile
import time

from stage1_integration import check


KEYS = ("owner", "network", "#history")


def read(reader, directory, before=None, keys=KEYS):
    command = [str(reader), *keys]
    if before is not None:
        command.append(str(before))
    result = subprocess.run(command, cwd=directory, capture_output=True, timeout=8)
    check(result.returncode == 0, result.stderr.decode(errors="replace"))
    return json.loads(result.stdout.decode("utf-8"))


def archive_case(reader, directory):
    data = directory / "Data"
    data.mkdir()
    archive = data / "Archive.db"
    # Use the original schema and sparse 64-bit IDs, without a migration.
    insert = "INSERT INTO Log VALUES(?,?,?,?,?,?,?,?)"
    expected = []
    same_second = int(time.time()) - 100
    next_id = 2 ** 31
    with closing(sqlite3.connect(archive)) as db:
        db.execute("CREATE TABLE Log(idx INTEGER PRIMARY KEY AUTOINCREMENT,userId TEXT NOT NULL,"
                   "serverName TEXT NOT NULL,channel TEXT NOT NULL,logTime INTEGER NOT NULL,"
                   "nickname TEXT,logType INTEGER NOT NULL,message TEXT)")
        for index in range(11):
            next_id += 5
            message = f"message {index:02}"
            db.execute(insert, (next_id, *KEYS, same_second, "Sender", 5, message))
            expected.append([same_second, "Sender", 5, message, next_id])
            for user, server, channel, kind in ((KEYS[0], KEYS[1], KEYS[2], 4),
                                                ("other user", KEYS[1], KEYS[2], 5),
                                                (KEYS[0], "other server", KEYS[2], 5),
                                                (KEYS[0], KEYS[1], "#other", 5)):
                next_id += 1
                db.execute(insert, (next_id, user, server, channel, same_second, "Excluded", kind, "excluded"))
        db.commit()
    original = read(reader, directory)
    check(original["messages"] == expected[-3:], original)
    # Both legacy reads retain their filters, types, order, metadata and now IDs.
    with closing(sqlite3.connect(archive)) as db:
        stored = db.execute("SELECT logTime,nickname,logType,message,idx FROM Log"
                            " WHERE userId=? AND serverName=? AND channel=? ORDER BY idx", KEYS).fetchall()
    check(original["range"] == original["recent"] == [list(row[:-1]) for row in stored], original)
    check(original["rangeIds"] == original["recentIds"] == [row[-1] for row in stored], original)

    # New arrivals cannot shift an existing exclusive ID boundary, regardless of clock changes.
    with closing(sqlite3.connect(archive)) as db:
        for stamp, message in ((same_second - 50, "arrived with earlier time"),
                                (int(time.time()) + 3600, "arrived with future time")):
            next_id += 5
            db.execute(insert, (next_id, *KEYS, stamp, "NewSender", 5, message))
        db.commit()
    page = original["messages"]
    complete = list(page)
    sizes = [len(page)]
    while page:
        page = read(reader, directory, page[0][-1])["messages"]
        sizes.append(len(page))
        complete = page + complete
    check(complete == expected and sizes == [3, 3, 3, 2, 0], (complete, sizes))
    check(read(reader, directory, 1)["messages"] == [], "A boundary before the first row returned data")
    check(read(reader, directory, 2 ** 63 - 1)["messages"] == read(reader, directory)["messages"],
          "The maximum signed 64-bit boundary did not preserve the latest order")
    refreshed = read(reader, directory)["messages"]
    check([row[3] for row in refreshed] == [expected[-1][3], "arrived with earlier time", "arrived with future time"],
          "The latest message query still depends on receipt time")
    check(read(reader, directory, expected[0][-1])["messages"] == [], "The oldest ID was included again")
    for index in range(3):
        changed = list(KEYS)
        changed[index] = "missing history"
        check(read(reader, directory, keys=changed)["messages"] == [], "Message pages leaked another history")
    print("PASS: existing schema, 64-bit IDs, legacy reads, same-second sparse pages, filtering, concurrent arrivals and short final page")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive_reader", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="sudagureum-stage4-archive-") as temporary:
        archive_case(args.archive_reader.resolve(), Path(temporary))


if __name__ == "__main__":
    main()
