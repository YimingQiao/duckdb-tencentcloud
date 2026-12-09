"""Replay the TPC-H demo offline, using DuckDB to format the fixture results."""

import os
import re
import subprocess
import sys

RESET = "\033[0m"
MUTED = "\033[90m"
YELLOW = "\033[33m"
CYAN = "\033[96m"

REGION = "ap-shanghai"
COS_APPID = os.environ.get("DEMO_COS_APPID", "1250000000")
TABLES = ("customer", "lineitem", "nation", "orders", "part", "partsupp", "region", "supplier")


def fixture_queries():
    buckets = ", ".join(
        f"('tpch-{suffix}-{COS_APPID}', '{REGION}', TIMESTAMPTZ '2026-01-{day} 09:00:00+08')"
        for day, suffix in enumerate(("data", "exports", "results"), 15)
    )
    schemas = ", ".join(f"('tpch', '{schema}', '{REGION}')" for schema in ("sf1", "sf10"))
    tables = ", ".join(f"('tpch', 'sf1', '{table}', '{REGION}')" for table in TABLES)
    fields = ", ".join(
        f"{{name: '{name}', type: '{type_name}', type_text: '{type_name}', comment: '', "
        "nullable: false, is_primary_key: false}"
        for name, type_name in (
            ("n_nationkey", "integer"),
            ("n_name", "string"),
            ("n_regionkey", "integer"),
            ("n_comment", "string"),
        )
    )
    location = f"cosn://tcs-tpch-demo-{COS_APPID}/warehouse/sf1/nation"
    return {
        "tencentcloud_identity": """
            SELECT '123456789012' AS account_id, '100000000001' AS user_id,
                   '100000000001' AS principal_id, 'qcs::cam::123456789012:uin/100000000001' AS arn,
                   'CAMUser' AS type, 'a0111111-1111-4111-8111-111111111111' AS request_id
        """,
        "cos_buckets": f"FROM (VALUES {buckets}) demo(name, region, created_at)",
        "tclake_catalogs": f"""
            SELECT 'a0222222-2222-4222-8222-222222222222' AS catalog_id, 'tpch' AS name,
                   'LAKEHOUSE' AS type, '{REGION}' AS region,
                   '2026-01-15 09:00:00' AS created_at, '2026-01-15 09:00:00' AS updated_at
        """,
        "tclake_schemas": f"FROM (VALUES {schemas}) demo(catalog_name, schema_name, region)",
        "tclake_tables": f"FROM (VALUES {tables}) demo(catalog_name, schema_name, table_name, region)",
        "tclake_table_info": f"""
            SELECT 'tpch' AS catalog_name, 'sf1' AS schema_name, 'nation' AS table_name, '{REGION}' AS region,
                   'TCIceberg' AS table_format, 'Managed' AS table_type, 'TPC-H nation' AS comment,
                   '{location}' AS location, '{location}/metadata/v1.metadata.json' AS metadata_location,
                   NULL::VARCHAR AS manifest_location, [{fields}] AS columns,
                   'a0333333-3333-4333-8333-333333333333' AS request_id
        """,
    }


def print_result(query, mode):
    # Subprocess arguments and queries are local fixtures. The recorded commands are never executed.
    output = subprocess.check_output(
        ["duckdb", "-no-agent", "-init", os.devnull, "-bail",
         "-cmd", f".mode {mode}", "-cmd", ".maxwidth 94", ":memory:", "-c",
         "SET autoinstall_known_extensions = false; SET TimeZone = 'Asia/Shanghai'; " + query],
        text=True,
    )
    print(output.rstrip(), end="\n\n")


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
    if not COS_APPID.isascii() or not COS_APPID.isdecimal():
        raise SystemExit("DEMO_COS_APPID must contain only digits")
    functions = fixture_queries()
    shell_prompt = os.environ.get("DEMO_SHELL_PROMPT", "yiqiao@YIMINGQIAO-MC1 ~ %")
    # Remove the hidden setup line from the terminal buffer before recording.
    sys.stdout.write("\033[2J\033[3J\033[H")
    if read_line(f"{YELLOW}{shell_prompt} ").strip() != "duckdb":
        raise SystemExit("Run this mock with docs/terminal-demo.tape")
    print(f"DuckDB {os.environ.get('DEMO_DUCKDB_VERSION', 'v2.0.1 (Cyanoptera)')}")
    print('Enter ".help" for usage hints.')
    buffer = []
    mode = "duckbox"
    while line := read_line("  " if buffer else f"{MUTED}memory {YELLOW}D "):
        if not buffer and line.strip() == ".mode line":
            mode = "line"
            continue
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
        match = re.match(r"FROM\s+([a-z_]+)\(", command, flags=re.IGNORECASE)
        if not match or match[1].lower() not in functions:
            raise SystemExit(f"Query missing from mock replay: {command}")
        print_result(functions[match[1].lower()], mode)


if __name__ == "__main__":
    main()
