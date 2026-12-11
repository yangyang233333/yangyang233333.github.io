"""MkDocs build hooks for the article archive (PaperHub Material theme).

1. on_config: regenerates search JSONs, archive page, homepage article list,
   and sets the archive as the only entry in the site navigation.
2. on_page_markdown: formats blog post pages with a single clean H1 title,
   normalized heading hierarchy, and a PaperHub-styled metadata strip (date,
   reading time, archive link, and clickable tag chips).
"""

from __future__ import annotations

import html
import importlib
import os
import re
import sys
from urllib.parse import quote

_POST_MAP: dict[str, dict] = {}


def _load_blog_data():
    here = os.path.dirname(os.path.abspath(__file__))
    if here not in sys.path:
        sys.path.insert(0, here)
    import gen_blog_data as gbd
    importlib.reload(gbd)
    return gbd.generate_all()


def on_config(config):
    global _POST_MAP
    try:
        posts, _stats, nav = _load_blog_data()
        _POST_MAP = {p["src_path"]: p for p in posts}
        config["nav"] = nav
    except Exception as exc:
        print(f"Warning: blog data generation failed: {exc}", file=sys.stderr)
    return config


def _has_body_h1(markdown: str) -> bool:
    in_fence = False
    for line in markdown.splitlines():
        stripped = line.lstrip()
        if stripped.startswith("```") or stripped.startswith("~~~"):
            in_fence = not in_fence
            continue
        if not in_fence and re.match(r"^#\s+\S", line):
            return True
    return False


def _demote_headings(markdown: str) -> str:
    """Shift Markdown ATX headings down by 1 level (# -> ##, ..., ##### -> ######)."""
    out: list[str] = []
    in_fence = False
    for line in markdown.splitlines():
        stripped = line.lstrip()
        if stripped.startswith("```") or stripped.startswith("~~~"):
            in_fence = not in_fence
            out.append(line)
            continue
        if not in_fence:
            m = re.match(r"^(#{1,5})(\s+.*)$", line)
            if m:
                out.append("#" + m.group(1) + m.group(2))
                continue
        out.append(line)
    return "\n".join(out)


def _rel_root(src_uri: str) -> str:
    parts = [p for p in src_uri.split("/") if p]
    if parts and parts[-1] == "index.md":
        depth = len(parts) - 1
    else:
        depth = len(parts)
    return "../" * depth


def on_page_markdown(markdown, page, config, files):
    src_uri = page.file.src_uri if page and page.file else ""
    post = _POST_MAP.get(src_uri)
    if not post:
        return markdown

    hide = list(page.meta.get("hide") or [])
    if "navigation" not in hide:
        hide.append("navigation")
    page.meta["hide"] = hide

    body = markdown
    if _has_body_h1(body):
        body = _demote_headings(body)

    root = _rel_root(src_uri)
    archive_url = root or "./"
    tags_html = ""
    if post["tags"]:
        chips = []
        for tag in post["tags"]:
            href = f"{root}search-keyword/?keyword={quote(tag)}"
            chips.append(
                f'<a class="post-meta__tag" href="{href}">{html.escape(tag)}</a>'
            )
        tags_html = f'<div class="post-meta__tags">{"".join(chips)}</div>'

    meta_items = []
    if post["date"]:
        meta_items.append(f'<span class="post-meta__item">📅 {html.escape(post["date"])}</span>')
    meta_items.append(
        f'<span class="post-meta__item">⏱️ 约 {post["reading_minutes"]} 分钟阅读</span>'
    )
    meta_items.append(
        f'<a class="post-meta__topic" href="{archive_url}">📚 全部文章归档</a>'
    )

    header = (
        f'# {post["title"]}\n\n'
        f'<div class="post-meta">\n'
        f'  <div class="post-meta__row">{" ".join(meta_items)}</div>\n'
        f'  {tags_html}\n'
        f'</div>\n\n'
    )
    return header + body
