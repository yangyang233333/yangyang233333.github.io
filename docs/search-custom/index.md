---
title: "按自定义条件检索 · Hellokitty's Blog"
description: "输入一次检索内容，自由勾选标签关键词、文章标题、正文摘要中任意一项或多项进行组合检索。"
hide:
  - toc
  - navigation
---

# 按自定义条件检索

输入一次检索内容，勾选它要匹配的项目（标签关键词 / 文章标题 / 正文摘要），可以只选一项，也可以同时选多项进行 OR / AND 组合检索。

<div class="catalog-search catalog-combo" data-custom-search>
  <form class="catalog-combo__form" role="search" novalidate>
    <fieldset class="catalog-combo__mode catalog-combo__fields-picker">
      <legend class="catalog-search__label">检索项目</legend>
      <label class="catalog-combo__mode-option">
        <input type="checkbox" name="catalog-combo-field" value="keyword" checked>
        <span>标签关键词</span>
      </label>
      <label class="catalog-combo__mode-option">
        <input type="checkbox" name="catalog-combo-field" value="title" checked>
        <span>文章标题</span>
      </label>
      <label class="catalog-combo__mode-option">
        <input type="checkbox" name="catalog-combo-field" value="abstract" checked>
        <span>正文摘要</span>
      </label>
    </fieldset>

    <div class="catalog-search__control">
      <input
        class="catalog-search__input"
        id="custom-search-input"
        type="search"
        placeholder="例如：KV Cache、SPDK、RDMA、GDS"
        autocomplete="off"
        spellcheck="false"
      >
      <button class="catalog-search__submit" type="submit">组合检索</button>
    </div>

    <div class="catalog-combo__footer">
      <fieldset class="catalog-combo__mode catalog-combo__match-mode">
        <legend class="catalog-search__label">组合方式</legend>
        <label class="catalog-combo__mode-option">
          <input type="radio" name="catalog-combo-mode" value="any" checked>
          <span>满足任一条件（OR）</span>
        </label>
        <label class="catalog-combo__mode-option">
          <input type="radio" name="catalog-combo-mode" value="all">
          <span>同时满足全部条件（AND）</span>
        </label>
      </fieldset>
      <button class="catalog-combo__reset" type="reset">清空条件</button>
    </div>

    <p class="catalog-search__hint" id="custom-search-hint" aria-live="polite">
      勾选多项时，“满足任一（OR）”更宽松，“同时满足（AND）”更精确。
    </p>
  </form>
</div>

<div class="wc-results" id="custom-search-results">
  <div class="wc-results__eyebrow">Custom Search</div>
  <div class="wc-results__title" id="custom-search-results-title">组合检索</div>
  <div class="wc-results__meta" id="custom-search-results-meta">
    输入检索内容并勾选检索项目后开始检索，结果会显示命中数与文章列表。
  </div>
  <div class="wc-results__list" id="custom-search-results-list">
    <div class="wc-results__empty">组合结果将显示文章标题、发布日期与命中片段。</div>
  </div>
</div>

[按标签/关键词检索](../search-keyword/index.md) · [按文章标题检索](../search-title/index.md) · [按正文摘要检索](../search-abstract/index.md) · [返回全部文章归档](../index.md)
