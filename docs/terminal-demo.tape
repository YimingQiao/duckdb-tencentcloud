# Run from the repository root: vhs docs/terminal-demo.tape
Output docs/terminal-demo.gif
Output docs/terminal-demo.mp4
Require python3

Set Shell "bash"
Set Columns 108
Set Rows 72
Set FontSize 20
Set FontFamily "Menlo, monospace"
Set LineHeight 1.08
Set Padding 24
Set Margin 4
Set MarginFill "#0d131c"
Set BorderRadius 13
Set WindowBar Colorful
Set WindowBarSize 38
Set Framerate 20
Set TypingSpeed 20ms
Set CursorBlink false
Set Theme { "name": "Tencent Cloud demo", "background": "#141d29", "foreground": "#e7edf5", "cursor": "#b3dfff", "selection": "#38556c", "black": "#141d29", "red": "#ef7777", "green": "#84cc9f", "yellow": "#ffe092", "blue": "#a0ccf8", "magenta": "#bba7ea", "cyan": "#a8dffc", "white": "#e7edf5", "brightBlack": "#8194aa", "brightRed": "#fa9891", "brightGreen": "#a4ddbb", "brightYellow": "#ffe7a4", "brightBlue": "#b8daff", "brightMagenta": "#cdb7fc", "brightCyan": "#c3e8ff", "brightWhite": "#f4f7fb" }

Env DEMO_DUCKDB_VERSION "v2.0.1 (Cyanoptera)"
Env DEMO_COS_APPID "1250000000"
Env DEMO_SHELL_PROMPT "yiqiao@YIMINGQIAO-MC1 ~ %"

Hide
Type "exec python3 -u docs/terminal-demo.py"
Enter
Wait+Line /YIMINGQIAO-MC1/
Show
Sleep 450ms

Type "duckdb"
Enter
Sleep 600ms

Type "INSTALL tencentcloud FROM community;"
Enter
Sleep 450ms
Type "LOAD tencentcloud;"
Enter
Sleep 500ms

Type "SELECT type FROM tencentcloud_identity();"
Enter
Sleep 850ms

Type "SELECT name, region"
Enter
Type "FROM cos_buckets(region := 'ap-shanghai')"
Enter
Type "ORDER BY name;"
Enter
Sleep 1100ms

Type "SELECT catalog_name, region FROM tclake_catalogs('ap-shanghai');"
Enter
Sleep 950ms

Type "FROM tclake_schemas('tpch') ORDER BY schema_name;"
Enter
Sleep 1000ms

Type "SELECT schema_name, table_name"
Enter
Type "FROM tclake_tables('tpch', 'sf1')"
Enter
Type "ORDER BY table_name;"
Enter
Sleep 1000ms

Type "SELECT table_format,"
Enter
Type "  list_transform(columns, lambda c: c.name) AS column_names, location"
Enter
Type "FROM tclake_table_metadata('tpch', 'sf1', 'nation');"
Enter
Sleep 4800ms
