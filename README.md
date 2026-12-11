# Hellokitty's Blog

基于 [MkDocs](https://www.mkdocs.org/) + [Material for MkDocs](https://squidfunk.github.io/mkdocs-material/)（采用 [PaperHub](https://github.com/xuanway/paperhub) 网站框架与紫色主题 UI）搭建，通过 GitHub Actions 自动构建并部署到 GitHub Pages。

- 🌐 线上地址：https://yangyang233333.github.io/
- 💻 项目仓库：https://github.com/yangyang233333/yangyang233333.github.io

## 目录结构

```
docs/index.md        由构建脚本自动生成的全部文章列表主页
docs/posts/          全部文章 Markdown 源文件（保持 /posts/<slug>/ URL 不变）
docs/search-*/       标签、标题、正文摘要、自定义组合 4 种检索页
docs/images|code|research/   静态图片、代码与研究数据（保持原路径不变）
docs/stylesheets/extra.css   PaperHub 风格样式（紫色亮/暗主题、居中文章列表、检索卡片等）
docs/assets/javascripts/custom.js  检索、热门标签下拉等交互逻辑
overrides/           Material 模板定制（SEO OpenGraph 元数据、隐藏主页默认标题）
scripts/gen_blog_data.py     自动扫描文章并生成主页列表与检索 JSON 索引
scripts/hooks.py     MkDocs 构建钩子
mkdocs.yml           站点配置
.github/workflows/deploy.yml GitHub Pages 自动部署工作流
```

## 本地构建与预览

```bash
python3 -m venv .venv && .venv/bin/python -m pip install -r requirements.txt
.venv/bin/mkdocs build
cd site && python3 -m http.server 8124
```

浏览器访问：http://127.0.0.1:8124/

实时热重载预览：

```bash
.venv/bin/mkdocs serve -a 127.0.0.1:8124
```

## 如何发布新文章

1. 在 `docs/posts/` 下新建 `<slug>.md`（或页面包 `docs/posts/<slug>/index.md`），写入 YAML frontmatter（`title`、`date`、`tags`）。
2. 运行 `mkdocs build`（或直接 `git push`），构建钩子会自动更新主页全部文章列表与检索索引并触发 GitHub Pages 部署。
