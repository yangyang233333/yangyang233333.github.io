---
title: "按文章标题检索 · Hellokitty's Blog"
description: "输入完整或部分中英文文章标题，检索全部技术文章。"
hide:
  - toc
  - navigation
---

# 按文章标题检索

输入完整文章标题或连续的标题片段进行检索，支持中英文标题。输入框为空时，下拉菜单会随机推荐 5 篇文章。

<div class="catalog-search" data-catalog-search="paper">
  <form class="catalog-search__form" role="search" novalidate>
    <label class="catalog-search__label" for="paper-search-input">文章标题</label>
    <div class="catalog-search__control">
      <input
        class="catalog-search__input"
        id="paper-search-input"
        type="search"
        placeholder="例如：SPDK、Mini-SGLang、Mooncake、FAST 26"
        autocomplete="off"
        spellcheck="false"
        aria-autocomplete="list"
        aria-controls="paper-search-suggestions"
        aria-expanded="false"
      >
      <button class="catalog-search__submit" type="submit">检索</button>
      <div
        class="catalog-search__suggestions"
        id="paper-search-suggestions"
        role="listbox"
        aria-label="文章标题建议"
        hidden
      ></div>
    </div>
    <p class="catalog-search__hint" aria-live="polite">支持中英文标题的部分词组及连续字符匹配；检索范围覆盖全部收录文章。</p>
  </form>
</div>

<div class="wc-results" id="paper-search-results">
  <div class="wc-results__eyebrow">Article Title Search</div>
  <div class="wc-results__title" id="paper-search-results-title">输入文章标题开始检索</div>
  <div class="wc-results__meta" id="paper-search-results-meta">可直接选择随机推荐，也可输入任意标题片段。</div>
  <div class="wc-results__list" id="paper-search-results-list">
    <div class="wc-results__empty">匹配结果将显示文章标题和发布日期。</div>
  </div>
</div>

[按标签/关键词检索](../search-keyword/index.md) · [按正文摘要检索](../search-abstract/index.md) · [按自定义条件检索](../search-custom/index.md) · [返回全部文章归档](../index.md)
