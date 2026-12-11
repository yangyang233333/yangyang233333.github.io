#!/usr/bin/env python3
"""Generate PaperHub-compatible search indices, root archive page, and nav.

Scans docs/posts/**/*.md and generates:
  - docs/assets/word_data.json      (tag/keyword catalog + site stats)
  - docs/assets/paper_data.json     (title catalog)
  - docs/assets/abstract_data.json  (excerpt/summary catalog)
  - docs/index.md                   (single root 全部文章归档 page with all posts)
and returns a single-root nav: 全部文章归档 (N) containing all posts.
"""

from __future__ import annotations

import hashlib
import json
import re
from collections import defaultdict
from datetime import datetime
from pathlib import Path
from typing import Any

import yaml

REPO_ROOT = Path(__file__).resolve().parent.parent
DOCS_DIR = REPO_ROOT / "docs"
POSTS_DIR = DOCS_DIR / "posts"
ASSETS_DIR = DOCS_DIR / "assets"


def parse_frontmatter(text: str) -> tuple[dict[str, Any], str]:
    m = re.match(r"^---\s*\n(.*?)\n---\s*\n?(.*)", text, re.S)
    if not m:
        return {}, text
    try:
        meta = yaml.safe_load(m.group(1)) or {}
        if not isinstance(meta, dict):
            meta = {}
    except Exception:
        meta = {}
    return meta, m.group(2)


def strip_markdown(text: str) -> str:
    text = re.sub(r"```.*?```", " ", text, flags=re.S)
    text = re.sub(r"<[^>]+>", " ", text)
    text = re.sub(r"!\[[^\]]*\]\([^)]+\)", " ", text)
    text = re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", text)
    text = re.sub(r"^[#>\-\*\+\s]+", "", text, flags=re.M)
    text = re.sub(r"[`*_~|]", " ", text)
    text = re.sub(r"\s+", " ", text).strip()
    return text


def estimate_reading_minutes(body: str) -> int:
    clean = strip_markdown(body)
    cjk = len(re.findall(r"[\u4e00-\u9fff]", clean))
    words = len(re.findall(r"[A-Za-z0-9_]+", clean))
    minutes = round((cjk / 400.0) + (words / 220.0))
    return max(1, minutes)


def extract_summary(meta: dict[str, Any], body: str, max_len: int = 180) -> str:
    for key in ("description", "summary"):
        val = meta.get(key)
        if isinstance(val, str) and val.strip():
            return val.strip()
    for block in re.split(r"\n\s*\n", body):
        b = block.strip()
        if not b or b.startswith("#") or b.startswith("```") or b.startswith("|") or b.startswith("!["):
            continue
        clean = strip_markdown(b)
        if len(clean) >= 20:
            return clean[:max_len] + ("…" if len(clean) > max_len else "")
    clean = strip_markdown(body)
    return clean[:max_len] + ("…" if len(clean) > max_len else "")


def extract_excerpt(body: str, max_len: int = 1600) -> str:
    clean = strip_markdown(body)
    if len(clean) <= max_len:
        return clean
    return clean[:max_len] + "…"


def normalize_date(raw: Any) -> str:
    if raw is None:
        return ""
    if isinstance(raw, datetime):
        return raw.strftime("%Y-%m-%d")
    s = str(raw).strip()
    m = re.match(r"(\d{4}-\d{2}-\d{2})", s)
    return m.group(1) if m else s[:10]


def scan_posts() -> list[dict[str, Any]]:
    posts: list[dict[str, Any]] = []
    if not POSTS_DIR.exists():
        return posts

    for path in sorted(POSTS_DIR.rglob("*.md")):
        rel = path.relative_to(DOCS_DIR).as_posix()
        if path.name == "index.md" and path.parent != POSTS_DIR:
            slug = path.parent.name
            url = f"posts/{slug}/"
        elif path.parent == POSTS_DIR and path.name != "index.md":
            slug = path.stem
            url = f"posts/{slug}/"
        else:
            continue

        text = path.read_text(encoding="utf-8")
        meta, body = parse_frontmatter(text)
        if meta.get("draft") is True:
            continue

        title = str(meta.get("title") or slug).strip()
        date_str = normalize_date(meta.get("date"))
        raw_tags = meta.get("tags") or []
        if isinstance(raw_tags, str):
            raw_tags = [raw_tags]
        tags = [str(t).strip() for t in raw_tags if str(t).strip()]

        posts.append({
            "slug": slug,
            "src_path": rel,
            "url": url,
            "title": title,
            "date": date_str,
            "month": date_str[:7] if len(date_str) >= 7 else "未归档",
            "tags": tags,
            "summary": extract_summary(meta, body),
            "excerpt": extract_excerpt(body),
            "reading_minutes": estimate_reading_minutes(body),
        })

    posts.sort(key=lambda p: (p["date"], p["slug"]), reverse=True)
    return posts


def _write_if_changed(path: Path, content: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists() and path.read_text(encoding="utf-8") == content:
        return
    path.write_text(content, encoding="utf-8")


def _md_escape_cell(text: str) -> str:
    return text.replace("|", "\\|").replace("\n", " ").strip()


def generate_json_assets(posts: list[dict[str, Any]]) -> dict[str, Any]:
    ASSETS_DIR.mkdir(parents=True, exist_ok=True)

    tag_groups: dict[str, list[dict[str, Any]]] = defaultdict(list)
    tag_display_counts: dict[str, dict[str, int]] = defaultdict(lambda: defaultdict(int))

    for p in posts:
        seen_keys = set()
        for t in p["tags"]:
            key = t.strip().lower()
            if not key or key in seen_keys:
                continue
            seen_keys.add(key)
            tag_display_counts[key][t.strip()] += 1
            tag_groups[key].append(p)

    keywords_list = []
    for key, plist in tag_groups.items():
        display = max(tag_display_counts[key].items(), key=lambda kv: (kv[1], kv[0]))[0]
        months = sorted({p["month"] for p in plist if p["month"]}, reverse=True)
        info = f"最新 {months[0]}" if months else ""
        keywords_list.append({
            "text": display,
            "count": len(plist),
            "trend": 1 if len(plist) >= 4 else 0,
            "conf_info": info,
            "search_term": display,
            "aliases": [],
            "auto": False,
            "papers": [
                {
                    "title": p["title"],
                    "title_zh": "",
                    "url": p["url"],
                    "conf": f"📅 {p['date']}",
                    "summary": p["summary"],
                }
                for p in plist
            ],
        })

    keywords_list.sort(key=lambda kw: (-kw["count"], kw["text"].lower()))

    today = datetime.now().strftime("%Y-%m-%d")
    content_hash = hashlib.sha256(
        "|".join(f"{p['slug']}:{p['date']}:{p['title']}" for p in posts).encode("utf-8")
    ).hexdigest()[:16]

    stats = {
        "total_papers": len(posts),
        "conferences_count": 1,
        "directions_count": len(keywords_list),
        "keywords_count": len(keywords_list),
    }

    word_data = {
        "updated": today,
        "content_hash": content_hash,
        "total_papers": len(posts),
        "stats": stats,
        "keywords": keywords_list,
    }
    _write_if_changed(
        ASSETS_DIR / "word_data.json",
        json.dumps(word_data, ensure_ascii=False, separators=(",", ":")),
    )

    paper_data = {
        "updated": today,
        "content_hash": content_hash,
        "total_papers": len(posts),
        "papers": [
            {
                "title": p["title"],
                "title_zh": "",
                "url": p["url"],
                "conf": f"📅 {p['date']}",
                "summary": p["summary"],
            }
            for p in posts
        ],
    }
    _write_if_changed(
        ASSETS_DIR / "paper_data.json",
        json.dumps(paper_data, ensure_ascii=False, separators=(",", ":")),
    )

    abstract_data = {
        "updated": today,
        "content_hash": content_hash,
        "total_abstracts": len(posts),
        "papers": [
            {
                "title": p["title"],
                "title_zh": "",
                "url": p["url"],
                "conf": f"📅 {p['date']}",
                "abstract_zh": p["excerpt"],
                "abstract_en": "",
                "abstract_other": " ".join(p["tags"]),
            }
            for p in posts
        ],
    }
    _write_if_changed(
        ASSETS_DIR / "abstract_data.json",
        json.dumps(abstract_data, ensure_ascii=False, separators=(",", ":")),
    )

    return stats


def generate_root_archive(posts: list[dict[str, Any]], stats: dict[str, Any]) -> None:
    rows = [
        "| 日期 | 文章标题 | 标签 |",
        "| --- | --- | --- |",
    ]
    for p in posts:
        tags_str = " · ".join(f"`{t}`" for t in p["tags"][:4])
        rows.append(
            f"| {p['date']} | [{_md_escape_cell(p['title'])}]({p['src_path']}) | {tags_str} |"
        )

    content = f"""---
title: "Hellokitty's Blog"
description: "Hellokitty's Blog 全部文章归档，聚焦 AI Infra、Storage、Compute、C++ / Rust 技术笔记与顶会论文导读。"
hide_title: true
search:
  exclude: true
hide:
  - toc
  - navigation
---

<div class="hero" markdown>

<p class="hero-subtitle">Compression is intelligence.</p>

</div>

<div class="directions-section directions-cta">
  <a class="directions-cta__button" href="search-keyword/">
    按标签 / 关键词检索
    <span aria-hidden="true">→</span>
  </a>
  <a class="directions-cta__button" href="search-title/">
    按文章标题检索
    <span aria-hidden="true">→</span>
  </a>
  <a class="directions-cta__button" href="search-abstract/">
    按正文摘要检索
    <span aria-hidden="true">→</span>
  </a>
  <a class="directions-cta__button" href="search-custom/">
    按自定义条件检索
    <span aria-hidden="true">→</span>
  </a>
</div>

---

<div class="post-list-wrap" markdown>

""" + "\n".join(rows) + "\n\n</div>\n"

    _write_if_changed(DOCS_DIR / "index.md", content)


def build_nav(posts: list[dict[str, Any]]) -> list[Any]:
    return [
        {"Hellokitty's Blog": "index.md"},
    ]


def generate_all() -> tuple[list[dict[str, Any]], dict[str, Any], list[Any]]:
    posts = scan_posts()
    stats = generate_json_assets(posts)
    generate_root_archive(posts, stats)
    nav = build_nav(posts)
    return posts, stats, nav


if __name__ == "__main__":
    posts, stats, _ = generate_all()
    print(f"Generated blog data for {len(posts)} posts, {stats['keywords_count']} tags.")
