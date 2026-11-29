#!/usr/bin/env python3
"""Analyse a PS Vita crash dump (psp2core-*.psp2dmp) against the loader's ELF.

    python3 -I tools/parse_core.py <dump.psp2dmp> [build/ios_loader] [--parser <vita-parse-core folder>]

Needs vita-parse-core (https://github.com/xyzz/vita-parse-core), by default in ~/vita-parse-core-master.
Old pyelftools versions shipped with it import collections.MutableMapping, which Python 3.10+ removed; this
wrapper restores those names before running it. The output shows the crashing thread, its registers and
the disassembly around PC/LR with source lines (the ELF keeps debug info).
"""
import collections
import collections.abc
import os
import runpy
import sys


def main():
    args = sys.argv[1:]
    parser = os.path.expanduser('~/vita-parse-core-master')
    if '--parser' in args:
        i = args.index('--parser')
        parser = os.path.expanduser(args[i + 1])
        del args[i:i + 2]
    if not args:
        sys.exit(__doc__)
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    dump = os.path.abspath(args[0])
    elf = os.path.abspath(args[1]) if len(args) > 1 else os.path.join(root, 'build', 'ios_loader')
    main_py = os.path.join(parser, 'main.py')
    if not os.path.exists(main_py):
        sys.exit(f'vita-parse-core not found at {parser} (use --parser <folder>)')
    for name in ('MutableMapping', 'Mapping', 'Sequence', 'MutableSequence'):
        setattr(collections, name, getattr(collections.abc, name))
    sys.path.insert(0, parser)
    sys.argv = ['main.py', dump, elf]
    runpy.run_path(main_py, run_name='__main__')


if __name__ == '__main__':
    main()
