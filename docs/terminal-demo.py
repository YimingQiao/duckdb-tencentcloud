"""Read the VHS demo keystrokes and replay the approved, offline TPC-H transcript."""

import os
import re
import sys

RESET = "\033[0m"
MUTED = "\033[90m"
YELLOW = "\033[33m"
CYAN = "\033[96m"
WHITE = "\033[97m"

REGION = "ap-shanghai"
COS_APPID = os.environ.get("DEMO_COS_APPID", "1250000000")
TABLES = ("customer", "lineitem", "nation", "orders", "part", "partsupp", "region", "supplier")


def print_table(columns, rows, types=None):
    types = types or ["varchar"] * len(columns)
    widths = [max(len(name), len(types[i]), *(len(row[i]) for row in rows)) + 2
              for i, name in enumerate(columns)]

    def border(left, join, right):
        print(MUTED + left + join.join("─" * width for width in widths) + right + RESET)

    def row(values, style, center=False):
        cells = []
        for value, width in zip(values, widths):
            text = value.center(width) if center else " " + value.ljust(width - 1)
            cells.append(style + text + MUTED)
        print(MUTED + "│" + "│".join(cells) + "│" + RESET)

    border("┌", "┬", "┐")
    row(columns, WHITE, center=True)
    row(types, MUTED, center=True)
    border("├", "┼", "┤")
    for values in rows:
        row(values, WHITE)
    border("└", "┴", "┘")
    print()


def read_line(prompt):
    sys.stdout.write(prompt + CYAN)
    sys.stdout.flush()
    try:
        line = sys.stdin.readline()
    finally:
        sys.stdout.write(RESET)
        sys.stdout.flush()
    return line


def main():
    functions = {
        "tencentcloud_identity": (("type",), [("CAMUser",)]),
        "cos_buckets": (("name", "region"),
                        [(f"tpch-{suffix}-{COS_APPID}", REGION) for suffix in ("data", "exports", "results")]),
        "tclake_catalogs": (("catalog_name", "region"), [("tpch", REGION)]),
        "tclake_schemas": (("catalog_name", "schema_name", "region"),
                           [("tpch", schema, REGION) for schema in ("sf1", "sf10")]),
        "tclake_tables": (("schema_name", "table_name"), [("sf1", table) for table in TABLES]),
        "tclake_table_metadata": (
            ("table_format", "column_names", "location"),
            [("TCIceberg", "[n_nationkey, n_name, n_regionkey, n_comment]",
              f"cosn://tpch-data-{COS_APPID}/sf1/nation")],
            ("varchar", "varchar[]", "varchar"),
        ),
    }
    shell_prompt = os.environ.get("DEMO_SHELL_PROMPT", "yiqiao@YIMINGQIAO-MC1 ~ %")
    # Remove the hidden setup line from the terminal buffer before recording.
    sys.stdout.write("\033[2J\033[3J\033[H")
    if read_line(f"{YELLOW}{shell_prompt} ").strip() != "duckdb":
        raise SystemExit("Run this mock with docs/terminal-demo.tape")
    print(f"DuckDB {os.environ.get('DEMO_DUCKDB_VERSION', 'v2.0.1 (Cyanoptera)')}")
    print('Enter ".help" for usage hints.')
    buffer = []
    while line := read_line("  " if buffer else f"{MUTED}memory {YELLOW}D "):
        buffer.append(line.strip())
        if not buffer[-1].endswith(";"):
            continue
        command = " ".join(buffer)
        buffer.clear()
        if command.lower() == "install tencentcloud from community;":
            continue
        if command.lower() == "load tencentcloud;":
            print()
            continue
        match = re.search(r"\bFROM\s+([a-z_]+)\(", command, flags=re.IGNORECASE)
        if not match or match[1].lower() not in functions:
            raise SystemExit(f"Query missing from mock replay: {command}")
        print_table(*functions[match[1].lower()])


if __name__ == "__main__":
    main()
