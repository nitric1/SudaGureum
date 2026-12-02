"""Check the compact toolbar with actual long IRC channel and topic data in Chrome."""
import argparse
from pathlib import Path
import tempfile

from mobile_drawers import run
from stage1_integration import certificate


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('executable', type=Path)
    parser.add_argument('--browser-channel', default='chrome')
    parser.add_argument('--openssl', default='openssl')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='suda-mobile-toolbar-') as temporary:
        root = Path(temporary)
        certificate(root, args.openssl)
        run(args, root,
            channel='#an-observatory-room-with-a-long-name-abcdefghijklmnopqrstuvwxyz',
            topic='Tonight\'s skywatch: telescope setup, detailed field notes and equipment checks; '
                  'long topic text remains available in Details while the compact toolbar stays on one row.',
            script=Path(__file__).with_suffix('.cjs'))
