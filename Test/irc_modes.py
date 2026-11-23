"""Keep the IRC worker alive across advertised modes, removals and unknown prefixes."""

import argparse
from pathlib import Path
import socket
import tempfile

from stage1_integration import check
from stage2_integration import ping, rows
from stage3_auth import certificate
from stage5_collection import RecoveryIrc, application, prepare, receive, wait_state


def mode_case(executable, directory, certificates):
    irc = RecoveryIrc()
    values = prepare(executable, directory, irc, certificates)
    channel = values["irc_channel"]
    try:
        with application(executable, directory, values):
            irc.wait("Collector", f"JOIN :{channel}")
            wait_state(values, 1, 0)
            conn = irc.connections[-1]
            commands = [
                ":local 005 Collector CHANMODES=beI,k,flj,imnt PREFIX=(Yov)!@+ :supported",
                f":local 353 Collector = {channel} :!Founder @+Collector +Voice",
                f":Operator!test@localhost MODE {channel} -f",
                f":Operator!test@localhost MODE {channel} -f+o Collector",
                f":Operator!test@localhost MODE {channel} +beIklov *!*@ban *!*@except *!*@invite secret 12 Collector Voice",
                f":Operator!test@localhost MODE {channel} -bIe-k+l *!*@ban *!*@invite *!*@except secret 8",
                f":Operator!test@localhost MODE {channel} +Y-o Founder Collector",
                f":Operator!test@localhost MODE {channel} -j+f 5",
                # Tolerate incomplete mode notifications without losing the connection.
                f":Operator!test@localhost MODE {channel} +o",
                f":Operator!test@localhost MODE {channel}",
            ]
            for index, command in enumerate(commands):
                irc.send(conn, (command + "\r\n").encode())
                ping(irc, conn, "Collector", f"mode-{index}")
            receive(irc, conn, values, "after-modes")
            check([record[7] for record in rows(Path(values["data_path"]) / "Archive.db")] == ["after-modes"],
                  "Channel mode processing stopped collection")
            check(len(irc.connections) == 1, "Channel mode processing disconnected IRC")
    finally:
        irc.close()
    print("PASS: type C removal, mixed argument modes, unknown/multiple PREFIX and incomplete MODE keep IRC collecting")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    with socket.socket() as probe:
        check(probe.connect_ex(("127.0.0.1", 44444)) != 0, "Port 44444 must be unused")
    with tempfile.TemporaryDirectory(prefix="sudagureum-modes-") as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        mode_case(args.executable.resolve(), root, root)


if __name__ == "__main__":
    main()
