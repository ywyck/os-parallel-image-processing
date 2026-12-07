import re, html, pathlib

src = pathlib.Path(r"C:\Users\ywyck\WorkBuddy\2026-12-07-20-20-47\技术设计文档\并行图像处理系统-技术设计文档-v1.1.md")
out = src.with_suffix(".html")
text = src.read_text(encoding="utf-8")

def inline(s):
    s = html.escape(s)
    s = re.sub(r"`([^`]+)`", r"<code>\1</code>", s)
    s = re.sub(r"\*\*([^*]+)\*\*", r"<strong>\1</strong>", s)
    return s

lines = text.split("\n")
body = []
toc = []
i = 0
in_table = False
in_list = False

def close_list():
    global in_list
    if in_list:
        body.append("</ul>")
        in_list = False

def close_table():
    global in_table
    if in_table:
        body.append("</tbody></table></div>")
        in_table = False

while i < len(lines):
    line = lines[i]
    stripped = line.strip()

    if stripped.startswith("|") and stripped.endswith("|"):
        close_list()
        cells = [c.strip() for c in stripped.strip("|").split("|")]
        if not in_table:
            in_table = True
            body.append('<div class="tw"><table><thead><tr>')
            for c in cells:
                body.append(f"<th>{inline(c)}</th>")
            body.append("</tr></thead><tbody>")
            i += 2
            continue
        body.append("<tr>")
        for c in cells:
            body.append(f"<td>{inline(c)}</td>")
        body.append("</tr>")
        i += 1
        continue
    else:
        close_table()

    if stripped == "---":
        close_list()
        body.append("<hr>")
        i += 1
        continue

    m = re.match(r"^(#{1,4}) (.+)$", stripped)
    if m:
        close_list()
        level = len(m.group(1))
        title = m.group(2)
        anchor = "s" + str(len(toc))
        if level <= 3:
            toc.append((level, title, anchor))
        body.append(f'<h{level} id="{anchor}">{inline(title)}</h{level}>')
        i += 1
        continue

    if stripped.startswith("- ") or re.match(r"^\d+\. ", stripped):
        if not in_list:
            body.append("<ul>")
            in_list = True
        content = re.sub(r"^(- |\d+\. )", "", stripped)
        body.append(f"<li>{inline(content)}</li>")
        i += 1
        continue
    else:
        close_list()

    if stripped == "":
        i += 1
        continue

    body.append(f"<p>{inline(stripped)}</p>")
    i += 1

close_list()
close_table()

nav = []
for level, title, anchor in toc:
    cls = {1: "n1", 2: "n2", 3: "n3"}.get(level, "n3")
    nav.append(f'<a class="{cls}" href="#{anchor}">{html.escape(title)}</a>')

doc = f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>并行图像处理与故障恢复系统 — 技术设计文档</title>
<style>
:root {{
  --bg: #ffffff;
  --panel: #f7f7f5;
  --border: #e4e3de;
  --text: #1f1f1c;
  --muted: #6b6a63;
  --accent: #534ab7;
  --accent-soft: #eeedfe;
  --code-bg: #f1efe8;
}}
* {{ box-sizing: border-box; }}
body {{
  margin: 0;
  font-family: -apple-system, "Segoe UI", "PingFang SC", "Microsoft YaHei", sans-serif;
  font-size: 15px;
  line-height: 1.75;
  color: var(--text);
  background: var(--bg);
}}
.wrap {{ display: flex; align-items: flex-start; }}
nav {{
  position: sticky;
  top: 0;
  width: 290px;
  max-height: 100vh;
  overflow-y: auto;
  padding: 28px 18px 40px;
  border-right: 1px solid var(--border);
  background: var(--panel);
  flex-shrink: 0;
}}
nav .ttl {{
  font-size: 13px;
  font-weight: 600;
  color: var(--muted);
  letter-spacing: .04em;
  margin-bottom: 14px;
  padding-bottom: 10px;
  border-bottom: 1px solid var(--border);
}}
nav a {{
  display: block;
  text-decoration: none;
  color: var(--muted);
  font-size: 13px;
  line-height: 1.5;
  padding: 4px 8px;
  border-radius: 6px;
  margin-bottom: 1px;
}}
nav a:hover {{ background: var(--accent-soft); color: var(--accent); }}
nav a.n1 {{ font-weight: 600; color: var(--text); margin-top: 10px; }}
nav a.n2 {{ padding-left: 8px; }}
nav a.n3 {{ padding-left: 22px; font-size: 12.5px; }}
main {{
  flex: 1;
  min-width: 0;
  padding: 40px 56px 80px;
  max-width: 1040px;
}}
h1 {{ font-size: 26px; font-weight: 600; margin: 0 0 6px; line-height: 1.35; }}
h2 {{
  font-size: 20px;
  font-weight: 600;
  margin: 46px 0 14px;
  padding-bottom: 8px;
  border-bottom: 1px solid var(--border);
  scroll-margin-top: 20px;
}}
h3 {{ font-size: 16.5px; font-weight: 600; margin: 30px 0 10px; scroll-margin-top: 20px; }}
h4 {{ font-size: 15px; font-weight: 600; margin: 22px 0 8px; color: var(--muted); }}
p {{ margin: 10px 0; }}
ul {{ margin: 10px 0; padding-left: 22px; }}
li {{ margin: 5px 0; }}
hr {{ border: 0; border-top: 1px solid var(--border); margin: 34px 0; }}
code {{
  background: var(--code-bg);
  padding: 1px 5px;
  border-radius: 4px;
  font-family: ui-monospace, "Cascadia Mono", Consolas, monospace;
  font-size: 13.5px;
}}
strong {{ font-weight: 600; }}
.tw {{ overflow-x: auto; margin: 14px 0; }}
table {{ border-collapse: collapse; width: 100%; font-size: 13.5px; }}
th, td {{
  border: 1px solid var(--border);
  padding: 8px 11px;
  text-align: left;
  vertical-align: top;
  line-height: 1.6;
}}
th {{ background: var(--panel); font-weight: 600; white-space: nowrap; }}
tbody tr:nth-child(even) {{ background: #fcfcfa; }}
@media (max-width: 900px) {{
  nav {{ display: none; }}
  main {{ padding: 24px 20px 60px; }}
}}
@media print {{
  nav {{ display: none; }}
  main {{ max-width: none; padding: 0; }}
  body {{ font-size: 11pt; }}
  h2 {{ page-break-after: avoid; }}
  table {{ page-break-inside: avoid; }}
}}
</style>
</head>
<body>
<div class="wrap">
<nav>
<div class="ttl">目录导航</div>
{"".join(nav)}
</nav>
<main>
{"".join(body)}
</main>
</div>
</body>
</html>
"""

out.write_text(doc, encoding="utf-8")
print("written:", out)
print("bytes:", len(doc))
