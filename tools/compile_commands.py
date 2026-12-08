"""Export the compiler commands printed by the Talios Makefile for clangd."""
import json
from pathlib import Path
import shlex
import subprocess
import sys
from tempfile import TemporaryDirectory


def compile_units(lines):
    for line in lines:
        args = shlex.split(line)
        if "-c" in args:
            yield args[args.index("-c") + 1], args, True
        elif "-o" in args:
            # The host heap check compiles several C inputs and links in one
            # command. clangd needs one input per entry with the same flags.
            end = args.index("-o")
            start = end
            while start > 0 and args[start - 1].endswith(".c"):
                start -= 1
            for source in args[start:end]:
                yield source, args[:start] + ["-c", source], False


def main(make, output):
    plan = subprocess.run(
        [make, "--no-print-directory", "--always-make", "--dry-run", "compdb-inputs"],
        # The recursive make inherits the jobserver descriptors from make -j.
        stdout=subprocess.PIPE, text=True, check=True, close_fds=False,
    )
    directory = str(Path.cwd())
    commands = {}
    for source, args, single_input in compile_units(plan.stdout.splitlines()):
        # The heap implementation is also built for the host. Prefer its
        # kernel command while retaining the host command for the test file.
        if single_input or source not in commands:
            commands[source] = {"directory": directory, "file": source, "arguments": args}
    if not commands:
        raise SystemExit("No compiler commands found in the make dry run")

    data = [commands[source] for source in sorted(commands)]
    path = Path(output)
    with TemporaryDirectory(dir=path.parent) as temp:
        pending = Path(temp) / path.name
        pending.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        pending.replace(path)
    print(f"Wrote {len(data)} compilation commands to {path}")


if __name__ == "__main__":
    main(*sys.argv[1:])
