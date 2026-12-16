#!/usr/bin/env python3
"""Summarises a profile written by UnleashedRecomp.exe --profile.

    python summarise_profile.py profile.bin [--exe UnleashedRecomp.exe] [--from S] [--to S]
        [--thread NAME_OR_ID] [--top N] [--tree PERCENT] [--depth N] [--focus FUNCTION]

Without --thread, lists the threads (how much each ran, the share of its
samples spent waiting) and the marks. With --thread, reports where that
thread's running samples are: by function alone, by function with what it
calls, and as a call tree.
"""
import argparse
import collections
import json
import os
import struct
import subprocess
import sys

RECORD_MODULE, RECORD_THREAD_NAME, RECORD_SAMPLE, RECORD_THREAD_TIME, RECORD_MARK = 1, 2, 3, 4, 5
MAGIC = 0x3130464F52505255

SYMBOLIZER = r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin\llvm-symbolizer.exe"

WAIT_WORDS = ("Wait", "Delay", "RemoveIoCompletion", "Yield", "GetMessage", "PeekMessage")


def read_profile(path):
    data = open(path, "rb").read()
    words = struct.unpack_from("<%dQ" % (len(data) // 8), data)
    assert words and words[0] == MAGIC, "not a profile"

    modules, names, samples, times, marks = [], {}, [], [], []
    stamps = {}
    i = 1

    def text(at, length):
        return data[at * 8:at * 8 + length].decode("utf-8", "replace")

    while i < len(words):
        kind = words[i] & 0xFF
        if kind == RECORD_MODULE:
            # The size's upper half is the PE header's time stamp (0 in older profiles).
            base, size, length = words[i + 1], words[i + 2], words[i + 3]
            modules.append((base, size & 0xFFFFFFFF, text(i + 4, length)))
            stamps[text(i + 4, length).lower()] = size >> 32
            i += 4 + (length + 7) // 8
        elif kind == RECORD_THREAD_NAME:
            thread, length = words[i + 1], words[i + 2]
            names[thread] = text(i + 3, length)
            i += 3 + (length + 7) // 8
        elif kind == RECORD_SAMPLE:
            depth = (words[i] >> 8) & 0xFFFFFF
            thread = words[i] >> 32
            samples.append((thread, words[i + 1], words[i + 2:i + 2 + depth]))
            i += 2 + depth
        elif kind == RECORD_THREAD_TIME:
            times.append((words[i] >> 32, words[i + 1], words[i + 2], words[i + 3]))
            i += 4
        elif kind == RECORD_MARK:
            time, length = words[i + 1], words[i + 2]
            marks.append((time, text(i + 3, length)))
            i += 3 + (length + 7) // 8
        else:
            raise ValueError("unknown record %d at word %d" % (kind, i))

    modules.sort()
    marks.sort()
    read_profile.stamps = stamps
    return modules, names, samples, times, marks


def pe_time_stamp(path):
    try:
        with open(path, "rb") as file:
            data = file.read(4096)
        pe = struct.unpack_from("<I", data, 0x3C)[0]
        return struct.unpack_from("<I", data, pe + 8)[0]
    except (OSError, struct.error):
        return None


def read_exports(path):
    """The exported functions of a DLL, as sorted (offset, name) pairs."""
    try:
        data = open(path, "rb").read()
        pe = struct.unpack_from("<I", data, 0x3C)[0]
        section_count = struct.unpack_from("<H", data, pe + 6)[0]
        optional_size = struct.unpack_from("<H", data, pe + 20)[0]
        optional = pe + 24
        if struct.unpack_from("<H", data, optional)[0] != 0x20B:
            return []
        export_rva = struct.unpack_from("<I", data, optional + 112)[0]
        sections = []
        for index in range(section_count):
            at = optional + optional_size + index * 40
            virtual_size, virtual_address, raw_size, raw_offset = struct.unpack_from("<IIII", data, at + 8)
            sections.append((virtual_address, max(virtual_size, raw_size), raw_offset))

        def offset_of(rva):
            for virtual_address, size, raw_offset in sections:
                if virtual_address <= rva < virtual_address + size:
                    return rva - virtual_address + raw_offset
            raise ValueError

        if export_rva == 0:
            return []
        directory = offset_of(export_rva)
        name_count = struct.unpack_from("<I", data, directory + 24)[0]
        functions, name_table, ordinals = struct.unpack_from("<III", data, directory + 28)
        functions, name_table, ordinals = offset_of(functions), offset_of(name_table), offset_of(ordinals)
        exports = []
        for index in range(name_count):
            name_at = offset_of(struct.unpack_from("<I", data, name_table + index * 4)[0])
            name = data[name_at:data.index(b"\0", name_at)].decode("ascii", "replace")
            ordinal = struct.unpack_from("<H", data, ordinals + index * 2)[0]
            exports.append((struct.unpack_from("<I", data, functions + ordinal * 4)[0], name))
        exports.sort()
        return exports
    except (OSError, ValueError, struct.error):
        return []


class Symbols:
    """Maps addresses to frames (innermost first, inlined functions included)."""

    def __init__(self, modules, exe):
        self.modules = modules
        self.exe = exe
        self.cache = {}
        self.exports = {}

    def export_at(self, path, offset):
        """The nearest exported function at or before an offset (system DLLs have no debug information here)."""
        if path not in self.exports:
            self.exports[path] = read_exports(path)
        exports = self.exports[path]
        low, high = 0, len(exports)
        while low < high:
            middle = (low + high) // 2
            if exports[middle][0] <= offset:
                low = middle + 1
            else:
                high = middle
        module_name = os.path.basename(path)
        # Far from any export, the name would be a guess.
        if low == 0 or offset - exports[low - 1][0] > 0x2000:
            return "[%s]" % module_name
        return "%s!%s" % (module_name, exports[low - 1][1])

    def module_of(self, address):
        low, high = 0, len(self.modules)
        while low < high:
            middle = (low + high) // 2
            if self.modules[middle][0] <= address:
                low = middle + 1
            else:
                high = middle
        if low == 0:
            return None
        base, size, path = self.modules[low - 1]
        return (base, path) if address - base < size else None

    def resolve(self, keys):
        """keys: (address, is_return_address)."""
        todo = [key for key in set(keys) if key not in self.cache]
        requests = []

        for address, is_return in todo:
            module = self.module_of(address)
            if module is None:
                self.cache[(address, is_return)] = [("[unknown code]", "", 0)]
                continue
            base, path = module
            # A return address is past the call: the call itself is a byte before.
            offset = address - base - (1 if is_return else 0)
            if os.path.basename(path).lower() == os.path.basename(self.exe).lower():
                requests.append(((address, is_return), self.exe, offset))
            else:
                self.cache[(address, is_return)] = [(self.export_at(path, offset), "", 0)]

        if not requests:
            return

        lines = "".join('"%s" 0x%x\n' % (path.replace("\\", "/"), offset) for _, path, offset in requests)
        result = subprocess.run([SYMBOLIZER, "--relative-address", "--inlining", "--output-style=JSON", "--demangle"],
                                input=lines.encode("utf-8"), stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        outputs = [line for line in result.stdout.decode("utf-8", "replace").splitlines() if line.strip()]

        for (key, path, offset), line in zip(requests, outputs):
            module_name = os.path.basename(path)
            is_exe = path == self.exe
            frames = []
            try:
                for symbol in json.loads(line).get("Symbol", []):
                    name = symbol.get("FunctionName") or ""
                    if not name or name == "??":
                        name = "[%s]" % module_name
                    elif not is_exe:
                        name = "%s!%s" % (module_name, name)
                    frames.append((name, os.path.basename(symbol.get("FileName") or ""), symbol.get("Line") or 0))
            except ValueError:
                pass
            self.cache[key] = frames or [("[%s]" % module_name, "", 0)]

        for key, _, _ in requests:
            self.cache.setdefault(key, [("[?]", "", 0)])

    def frames(self, address, is_return):
        return self.cache[(address, is_return)]


def is_waiting(frames):
    name = frames[0][0]
    if "!" not in name:
        return False
    module, function = name.split("!", 1)
    if module.lower() not in ("ntdll.dll", "win32u.dll"):
        return False
    return function[:2] in ("Nt", "Zw") and any(word in function for word in WAIT_WORDS)


def short(name, width=110):
    return name if len(name) <= width else name[:width - 3] + "..."


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("profile")
    parser.add_argument("--exe", default=None)
    parser.add_argument("--from", dest="start", type=float, default=0.0)
    parser.add_argument("--to", dest="end", type=float, default=1e18)
    parser.add_argument("--thread", default=None)
    parser.add_argument("--top", type=int, default=40)
    parser.add_argument("--tree", type=float, default=1.0, help="smallest share (%%) of the thread's running samples a tree node is shown at")
    parser.add_argument("--depth", type=int, default=40)
    parser.add_argument("--focus", default=None, help="only samples with this function on the stack; the tree starts there")
    parser.add_argument("--lines", action="store_true", help="also list the hottest source lines")
    args = parser.parse_args()

    modules, names, samples, times, marks = read_profile(args.profile)

    exe = args.exe
    ran = next((path for _, _, path in modules if path.lower().endswith(".exe")), "")
    if exe is None:
        exe = ran

    # Names come from the exe and its PDB on disk: a rebuild since the profile
    # was taken gives wrong ones. Keep a copy of both to read old profiles (--exe).
    stamp = read_profile.stamps.get(ran.lower(), 0)
    on_disk = pe_time_stamp(exe)
    if stamp != 0 and on_disk is not None and on_disk != stamp:
        print("WARNING: %s is not the build this profile ran (time stamp %08X, the file's %08X): function names will be wrong." % (exe, stamp, on_disk))

    start, end = args.start * 1e6, args.end * 1e6
    samples = [s for s in samples if start <= s[1] < end]

    if not samples:
        print("No samples.")
        return

    first, last = min(s[1] for s in samples), max(s[1] for s in samples)
    print("%d samples from %.1f to %.1f s; %d modules; exe %s" % (len(samples), first / 1e6, last / 1e6, len(modules), exe))

    symbols = Symbols(modules, exe)

    by_thread = collections.defaultdict(list)
    for thread, time, addresses in samples:
        by_thread[thread].append((time, addresses))

    def label(thread):
        return "%s (%d)" % (names.get(thread, "?"), thread)

    if args.thread is None:
        # Only the innermost frames are needed to tell waiting from running.
        symbols.resolve((addresses[0], False) for _, _, addresses in samples)

        ran = collections.defaultdict(lambda: [0, 0])
        for thread, time, cycles, elapsed in times:
            if start <= time < end:
                ran[thread][0] += cycles
                ran[thread][1] += elapsed

        print("\nThreads (cpu: share of the time the thread ran; samples; share of the samples waiting):")
        rows = []
        for thread, entries in by_thread.items():
            waiting = sum(1 for _, addresses in entries if is_waiting(symbols.frames(addresses[0], False)))
            cycles, elapsed = ran.get(thread, (0, 0))
            rows.append((cycles / elapsed if elapsed else 0.0, len(entries), waiting, thread))
        for cpu, count, waiting, thread in sorted(rows, reverse=True):
            print("  %5.1f%% cpu  %7d samples  %5.1f%% waiting  %s" % (cpu * 100, count, 100.0 * waiting / count, label(thread)))

        if marks:
            print("\nMarks:")
            for time, text in marks:
                if start <= time < end:
                    print("  %7.1f s  %s" % (time / 1e6, text))
        return

    wanted = [thread for thread in by_thread if str(thread) == args.thread or names.get(thread, "").lower() == args.thread.lower()]
    if not wanted:
        wanted = [thread for thread in by_thread if args.thread.lower() in names.get(thread, "").lower()]
    if not wanted:
        print("No such thread.")
        return

    entries = [entry for thread in wanted for entry in by_thread[thread]]
    print("Thread %s: %d samples" % (", ".join(label(thread) for thread in wanted), len(entries)))

    keys = set()
    for _, addresses in entries:
        for index, address in enumerate(addresses):
            keys.add((address, index != 0))
    symbols.resolve(keys)

    # Each sample as a list of frames from the outermost to the innermost.
    stacks = []
    waiting = 0
    for _, addresses in entries:
        if is_waiting(symbols.frames(addresses[0], False)):
            waiting += 1
            continue
        stack = []
        for index in range(len(addresses) - 1, -1, -1):
            stack.extend(reversed(symbols.frames(addresses[index], index != 0)))
        if args.focus is not None:
            at = next((i for i, frame in enumerate(stack) if args.focus in frame[0]), None)
            if at is None:
                continue
            stack = stack[at:]
        stacks.append(stack)

    running = len(entries) - waiting
    print("Running %d (%.1f%%), waiting %d (%.1f%%)%s" % (running, 100.0 * running / len(entries), waiting, 100.0 * waiting / len(entries),
          "; with %s on the stack: %d (%.1f%% of running)" % (args.focus, len(stacks), 100.0 * len(stacks) / max(1, running)) if args.focus else ""))

    total = max(1, running)

    self_time = collections.Counter()
    inclusive = collections.Counter()
    lines = collections.Counter()
    for stack in stacks:
        self_time[stack[-1][0]] += 1
        lines[(stack[-1][0], stack[-1][1], stack[-1][2])] += 1
        for name in set(frame[0] for frame in stack):
            inclusive[name] += 1

    print("\nBy function alone (% of the thread's running samples):")
    for name, count in self_time.most_common(args.top):
        print("  %5.2f%%  %s" % (100.0 * count / total, short(name)))

    print("\nBy function with what it calls:")
    for name, count in inclusive.most_common(args.top):
        print("  %5.2f%%  %s" % (100.0 * count / total, short(name)))

    if args.lines:
        print("\nBy source line:")
        for (name, file, line), count in lines.most_common(args.top):
            print("  %5.2f%%  %s:%d  %s" % (100.0 * count / total, file, line, short(name, 80)))

    print("\nCall tree (nodes of at least %.1f%%):" % args.tree)
    tree = {}
    for stack in stacks:
        node = tree
        for frame in stack[:args.depth]:
            child = node.setdefault(frame[0], [0, {}])
            child[0] += 1
            node = child[1]

    def show(node, indent):
        for name, (count, children) in sorted(node.items(), key=lambda item: -item[1][0]):
            if 100.0 * count / total < args.tree:
                continue
            print("  %5.2f%%  %s%s" % (100.0 * count / total, "  " * indent, short(name, 120)))
            show(children, indent + 1)

    show(tree, 0)


if __name__ == "__main__":
    main()
