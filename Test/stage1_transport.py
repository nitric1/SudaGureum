"""Run the controlled IRC transport ordering checks with a disposable archive."""

import argparse
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='sudagureum-transport-') as temporary:
        subprocess.run([str(args.executable.resolve())], cwd=temporary, check=True)


if __name__ == '__main__':
    main()
