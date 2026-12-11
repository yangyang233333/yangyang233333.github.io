---
title: "按正文摘要检索 · Hellokitty's Blog"
description: "输入完整或部分词组，检索全部文章的摘要与正文内容。"
hide:
  - toc
  - navigation
---

# 按正文摘要检索

输入词组或连续片段，在全部文章的摘要与核心正文中进行检索并高亮命中片段。输入框为空时，下拉菜单会随机推荐 5 篇文章。

<div class="catalog-search" data-catalog-search="abstract">
  <form class="catalog-search__form" role="search" novalidate>
    <label class="catalog-search__label" for="abstract-search-input">摘要 / 正文内容</label>
    <div class="catalog-search__control">
      <input
        class="catalog-search__input"
        id="abstract-search-input"
        type="search"
        placeholder="例如：零拷贝、Prefill/Decode、io_uring、DMA"
        autocomplete="off"
        spellcheck="false"
        aria-autocomplete="list"
        aria-controls="abstract-search-suggestions"
        aria-expanded="false"
      >
      <button class="catalog-search__submit" type="submit">检索</button>
      <div
        class="catalog-search__suggestions"
        id="abstract-search-suggestions"
        role="listbox"
        aria-label="文章内容建议"
        hidden
      ></div>
    </div>
    <p class="catalog-search__hint" aria-live="polite">支持中英文片段连续字符匹配，并自动定位高亮命中上下文。</p>
  </form>
</div>

<div class="wc-results" id="abstract-search-results">
  <div class="wc-results__eyebrow">Article Content Search</div>
  <div class="wc-results__title" id="abstract-search-results-title">输入内容片段开始检索</div>
  <div class="wc-results__meta" id="abstract-search-results-meta">可直接选择随机推荐，也可输入任意中英文关键词片段。</div>
  <div class="wc-results__list" id="abstract-search-results-list">
    <div class="wc-results__empty">匹配结果将显示文章标题、发布日期与命中片段。</div>
  </div>
</div>

[按标签/关键词检索](../search-keyword/index.md) · [按文章标题检索](../search-title/index.md) · [按自定义条件检索](../search-custom/index.md) · [返回全部文章归档](../index.md)
