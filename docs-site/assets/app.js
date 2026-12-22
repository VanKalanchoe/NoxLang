// NoxLang Documentation Website — Zero-Install Interactive SPA Engine
// Works locally over file:/// or hosted on GitHub Pages / Read the Docs.

(function () {
    "use strict";

    function safeGetTheme() {
        try {
            var stored = window.localStorage && window.localStorage.getItem("noxlang-docs-theme");
            if (stored === "light" || stored === "dark") return stored;
        } catch (e) {}
        return "dark";
    }

    function safeSetTheme(t) {
        try {
            if (window.localStorage) window.localStorage.setItem("noxlang-docs-theme", t);
        } catch (e) {}
    }

    var state = {
        currentPageId: "index",
        theme: safeGetTheme()
    };

    document.documentElement.setAttribute("data-theme", state.theme);

    function escapeHtml(text) {
        return text
            .replace(/&/g, "&amp;")
            .replace(/</g, "&lt;")
            .replace(/>/g, "&gt;")
            .replace(/"/g, "&quot;")
            .replace(/'/g, "&#039;");
    }

    // Lightweight NoxLang syntax highlighter for fenced ```noxl code blocks
    function highlightNoxl(raw) {
        var tokens = [];
        var i = 0;
        var n = raw.length;

        function pushSpan(cls, txt) {
            tokens.push('<span class="' + cls + '">' + escapeHtml(txt) + '</span>');
        }

        var kwSet = /^(let|var|func|struct|class|component|interface|enum|signal|import|if|else|match|while|loop|for|in|break|continue|return|race|sync|spawn|await|true|false|self|map)$/;
        var typeSet = /^(int|float|bool|string|void|List|Map)$/;

        while (i < n) {
            // Line comment
            if (raw[i] === "/" && raw[i + 1] === "/") {
                var endC = raw.indexOf("\n", i);
                if (endC === -1) endC = n;
                pushSpan("tok-cmt", raw.slice(i, endC));
                i = endC;
                continue;
            }
            // Block comment
            if (raw[i] === "/" && raw[i + 1] === "*") {
                var endB = raw.indexOf("*/", i + 2);
                endB = endB === -1 ? n : endB + 2;
                pushSpan("tok-cmt", raw.slice(i, endB));
                i = endB;
                continue;
            }
            // String literal
            if (raw[i] === '"') {
                var j = i + 1;
                while (j < n && raw[j] !== '"') {
                    if (raw[j] === "\\" && j + 1 < n) j += 2;
                    else j++;
                }
                if (j < n) j++;
                pushSpan("tok-str", raw.slice(i, j));
                i = j;
                continue;
            }
            // Effect specifiers <decides> <suspends>
            if (raw[i] === "<") {
                var mEff = raw.slice(i).match(/^<(decides|suspends|transacts|computes)>/);
                if (mEff) {
                    pushSpan("tok-eff", mEff[0]);
                    i += mEff[0].length;
                    continue;
                }
            }
            // Attributes @export
            if (raw[i] === "@") {
                var mAttr = raw.slice(i).match(/^@[A-Za-z_][A-Za-z0-9_]*/);
                if (mAttr) {
                    pushSpan("tok-attr", mAttr[0]);
                    i += mAttr[0].length;
                    continue;
                }
            }
            // Numbers
            if (/[0-9]/.test(raw[i])) {
                var mNum = raw.slice(i).match(/^(0x[0-9A-Fa-f_]+|0b[01_]+|[0-9][0-9_]*(\.[0-9_]+)?([eE][+-]?[0-9_]+)?)/);
                if (mNum) {
                    pushSpan("tok-num", mNum[0]);
                    i += mNum[0].length;
                    continue;
                }
            }
            // Identifiers / Keywords / Types
            if (/[A-Za-z_]/.test(raw[i])) {
                var mId = raw.slice(i).match(/^[A-Za-z_][A-Za-z0-9_]*/);
                var word = mId[0];
                if (kwSet.test(word)) pushSpan("tok-kw", word);
                else if (typeSet.test(word) || /^[A-Z]/.test(word)) pushSpan("tok-type", word);
                else tokens.push(escapeHtml(word));
                i += word.length;
                continue;
            }
            tokens.push(escapeHtml(raw[i]));
            i++;
        }
        return tokens.join("");
    }

    function formatInline(text) {
        // Protect inline code spans first
        var codeSpans = [];
        text = text.replace(/`([^`]+)`/g, function (_, code) {
            var idx = codeSpans.length;
            codeSpans.push("<code>" + escapeHtml(code) + "</code>");
            return "\x00CODE" + idx + "\x00";
        });

        text = escapeHtml(text);
        text = text.replace(/\[([^\]]+)\]\((#[^)]+)\)/g, '<a href="$2" class="internal-doc-link">$1</a>');
        text = text.replace(/\[([^\]]+)\]\((https?:\/\/[^)]+)\)/g, '<a href="$2" target="_blank" rel="noopener">$1</a>');
        text = text.replace(/\*\*([^*]+)\*\*/g, "<strong>$1</strong>");
        text = text.replace(/\*([^*]+)\*/g, "<em>$1</em>");

        text = text.replace(/\x00CODE(\d+)\x00/g, function (_, idx) {
            return codeSpans[parseInt(idx, 10)];
        });
        return text;
    }

    function parseMarkdown(md) {
        var lines = md.split(/\r?\n/);
        var html = [];
        var inCode = false, codeLang = "", codeLines = [];
        var inTable = false, tableLines = [];
        var inList = false, listTag = "ul";
        var inAdmonition = false, admType = "note", admTitle = "", admLines = [];
        var inPipeline = false, pipeLines = [];
        var inChart = false, chartTitle = "", chartLines = [];

        function flushList() {
            if (inList) { html.push("</" + listTag + ">"); inList = false; }
        }

        function flushTable() {
            if (!inTable) return;
            if (tableLines.length >= 2) {
                var ths = tableLines[0].split("|").slice(1, -1).map(function (c) { return "<th>" + formatInline(c.trim()) + "</th>"; }).join("");
                var rows = [];
                for (var r = 2; r < tableLines.length; r++) {
                    var cells = tableLines[r].split("|").slice(1, -1);
                    if (!cells.length) continue;
                    rows.push("<tr>" + cells.map(function (c) { return "<td>" + formatInline(c.trim()) + "</td>"; }).join("") + "</tr>");
                }
                html.push('<div class="table-wrap"><table class="docutils"><thead><tr>' + ths + "</tr></thead><tbody>" + rows.join("") + "</tbody></table></div>");
            }
            tableLines = [];
            inTable = false;
        }

        function flushAdmonition() {
            if (!inAdmonition) return;
            var body = admLines.map(function (l) { return "<p>" + formatInline(l) + "</p>"; }).join("");
            html.push('<div class="admonition ' + admType + '"><div class="admonition-title">' + escapeHtml(admTitle) + '</div><div class="admonition-body">' + body + "</div></div>");
            admLines = [];
            inAdmonition = false;
        }

        function flushPipeline() {
            if (!inPipeline) return;
            var cards = pipeLines.map(function (l) {
                var p = l.split("|").map(function (s) { return s.trim(); });
                return '<div class="pipeline-step"><div class="pipeline-step-num">' + escapeHtml(p[0] || "") +
                    '</div><div class="pipeline-step-title">' + formatInline(p[1] || "") +
                    '</div><div class="pipeline-step-desc">' + formatInline(p[2] || "") + "</div></div>";
            }).join("");
            html.push('<div class="pipeline-diagram">' + cards + "</div>");
            pipeLines = [];
            inPipeline = false;
        }

        function flushChart() {
            if (!inChart) return;
            var items = chartLines.map(function (l) {
                var p = l.split("|").map(function (s) { return s.trim(); });
                return {
                    label: p[0] || "",
                    val: parseFloat(p[1] || "0"),
                    cls: (p[2] || "vm").replace(/[^a-z0-9-]/gi, ""),
                    unit: p[3] || "ms"
                };
            });
            var maxVal = 0.0001;
            for (var c = 0; c < items.length; c++) {
                if (items[c].val > maxVal) maxVal = items[c].val;
            }
            var rows = items.map(function (it) {
                var pct = Math.max(2, Math.round((it.val / maxVal) * 1000) / 10);
                var fmt = it.val < 1.0 ? it.val.toFixed(3) : it.val.toFixed(2);
                return '<div class="bench-row">' +
                    '<div class="bench-label">' + escapeHtml(it.label) + '</div>' +
                    '<div class="bench-track"><div class="bench-bar ' + it.cls + '" style="width:' + pct + '%"></div></div>' +
                    '<div class="bench-val">' + escapeHtml(fmt + " " + it.unit) + '</div>' +
                    '</div>';
            }).join("");
            html.push('<div class="bench-chart"><div class="bench-chart-title">' + formatInline(chartTitle) + '</div>' + rows + '</div>');
            chartLines = [];
            chartTitle = "";
            inChart = false;
        }

        for (var i = 0; i < lines.length; i++) {
            var line = lines[i];

            // Fenced code blocks
            if (line.trim().indexOf("```") === 0) {
                if (inCode) {
                    var rawCode = codeLines.join("\n");
                    var rendered = (codeLang === "noxl" || codeLang === "noxlang") ? highlightNoxl(rawCode) : escapeHtml(rawCode);
                    html.push(
                        '<div class="code-block-wrap">' +
                        '<div class="code-block-header"><span>' + escapeHtml(codeLang || "text") + '</span>' +
                        '<button class="copy-btn" data-copy="1">Copy</button></div>' +
                        '<pre><code>' + rendered + "</code></pre></div>"
                    );
                    inCode = false; codeLang = ""; codeLines = [];
                } else {
                    flushList(); flushTable(); flushAdmonition(); flushPipeline(); flushChart();
                    inCode = true;
                    codeLang = line.trim().slice(3).trim();
                }
                continue;
            }
            if (inCode) { codeLines.push(line); continue; }

            // Custom :::pipeline block
            if (line.trim() === ":::pipeline") { flushList(); flushTable(); inPipeline = true; continue; }
            if (inPipeline) {
                if (line.trim() === ":::") flushPipeline();
                else if (line.trim()) pipeLines.push(line.trim());
                continue;
            }

            // Custom :::barchart Title block
            var mChart = line.trim().match(/^:::barchart\s*(.*)$/);
            if (mChart) {
                flushList(); flushTable();
                inChart = true;
                chartTitle = mChart[1] || "Benchmark";
                continue;
            }
            if (inChart) {
                if (line.trim() === ":::") flushChart();
                else if (line.trim()) chartLines.push(line.trim());
                continue;
            }

            // Custom :::note / :::tip / :::warning blocks
            var mAdm = line.trim().match(/^:::(note|tip|warning)\s*(.*)$/);
            if (mAdm) {
                flushList(); flushTable();
                inAdmonition = true;
                admType = mAdm[1];
                admTitle = mAdm[2] || mAdm[1].toUpperCase();
                continue;
            }
            if (inAdmonition) {
                if (line.trim() === ":::") flushAdmonition();
                else if (line.trim()) admLines.push(line.trim());
                continue;
            }

            // Tables
            if (line.trim().indexOf("|") === 0 && line.trim().lastIndexOf("|") === line.trim().length - 1) {
                flushList();
                inTable = true;
                tableLines.push(line.trim());
                continue;
            } else if (inTable) {
                flushTable();
            }

            // Blank line
            if (!line.trim()) { flushList(); continue; }

            // Horizontal rule
            if (line.trim() === "---") { flushList(); html.push("<hr>"); continue; }

            // Headings
            var mH = line.match(/^(#{1,3})\s+(.*)$/);
            if (mH) {
                flushList();
                var lvl = mH[1].length;
                html.push("<h" + lvl + ">" + formatInline(mH[2]) + "</h" + lvl + ">");
                continue;
            }

            // Unordered / Ordered lists
            var mUl = line.match(/^\s*[-*]\s+(.*)$/);
            if (mUl) {
                if (!inList || listTag !== "ul") { flushList(); listTag = "ul"; html.push("<ul>"); inList = true; }
                html.push("<li>" + formatInline(mUl[1]) + "</li>");
                continue;
            }
            var mOl = line.match(/^\s*\d+\.\s+(.*)$/);
            if (mOl) {
                if (!inList || listTag !== "ol") { flushList(); listTag = "ol"; html.push("<ol>"); inList = true; }
                html.push("<li>" + formatInline(mOl[1]) + "</li>");
                continue;
            }

            flushList();
            html.push("<p>" + formatInline(line) + "</p>");
        }

        flushList(); flushTable(); flushAdmonition(); flushPipeline(); flushChart();
        return html.join("\n");
    }

    function wireCopyButtons(container) {
        var btns = container.querySelectorAll(".copy-btn");
        for (var i = 0; i < btns.length; i++) {
            btns[i].addEventListener("click", function (ev) {
                var btn = ev.currentTarget;
                var codeEl = btn.closest(".code-block-wrap").querySelector("pre code");
                var txt = codeEl ? codeEl.textContent : "";
                if (navigator.clipboard && navigator.clipboard.writeText) {
                    navigator.clipboard.writeText(txt).then(function () {
                        btn.textContent = "Copied!";
                        setTimeout(function () { btn.textContent = "Copy"; }, 1400);
                    });
                }
            });
        }
    }

    function renderPage(pageId) {
        var pages = window.NOXLANG_PAGES || [];
        var idx = -1;
        for (var i = 0; i < pages.length; i++) {
            if (pages[i].id === pageId) { idx = i; break; }
        }
        if (idx === -1) idx = 0;
        var page = pages[idx];
        state.currentPageId = page.id;

        var body = document.getElementById("doc-content-body");
        var trail = document.getElementById("breadcrumb-trail");
        var footerHtml = '<div class="page-footer-nav">';
        if (idx > 0) {
            footerHtml += '<a class="footer-nav-btn" href="#' + pages[idx - 1].id + '">&larr; ' + escapeHtml(pages[idx - 1].title) + "</a>";
        } else {
            footerHtml += "<span></span>";
        }
        if (idx + 1 < pages.length) {
            footerHtml += '<a class="footer-nav-btn" href="#' + pages[idx + 1].id + '">' + escapeHtml(pages[idx + 1].title) + " &rarr;</a>";
        }
        footerHtml += "</div>";

        body.innerHTML = parseMarkdown(page.content) + footerHtml;
        wireCopyButtons(body);

        if (trail) {
            trail.innerHTML = '<a href="#index">NoxLang Docs</a> &raquo; <span>' + escapeHtml(page.section) + "</span> &raquo; <span>" + escapeHtml(page.title) + "</span>";
        }

        // Update sidebar active state
        var items = document.querySelectorAll("#rtd-menu .nav-item");
        for (var k = 0; k < items.length; k++) {
            var a = items[k].querySelector("a");
            var isMatch = a && a.getAttribute("href") === "#" + page.id;
            items[k].classList.toggle("active", !!isMatch);
        }

        window.scrollTo(0, 0);
    }

    function renderSearch(query) {
        var q = query.trim().toLowerCase();
        if (!q) {
            renderPage(state.currentPageId);
            return;
        }
        var pages = window.NOXLANG_PAGES || [];
        var matches = [];
        for (var i = 0; i < pages.length; i++) {
            var p = pages[i];
            var haystack = (p.title + " " + p.section + " " + p.content).toLowerCase();
            var pos = haystack.indexOf(q);
            if (pos !== -1) {
                var snippetPos = p.content.toLowerCase().indexOf(q);
                var snippet = snippetPos !== -1
                    ? p.content.slice(Math.max(0, snippetPos - 60), snippetPos + 140).replace(/\n/g, " ")
                    : p.content.slice(0, 140).replace(/\n/g, " ");
                matches.push({ page: p, snippet: snippet });
            }
        }

        var body = document.getElementById("doc-content-body");
        var html = '<h1>Search Results for "' + escapeHtml(query) + '"</h1>';
        if (matches.length === 0) {
            html += "<p>No matching documentation pages found. Try searching for <code>decides</code>, <code>race</code>, <code>Map</code>, <code>struct</code>, <code>HostRegistry</code>, or <code>hot_reload</code>.</p>";
        } else {
            html += "<p>Found " + matches.length + " matching page(s):</p>";
            for (var m = 0; m < matches.length; m++) {
                html += '<div class="search-result-card">' +
                    '<a href="#' + matches[m].page.id + '">' + escapeHtml(matches[m].page.title) + "</a>" +
                    ' <span class="nav-badge">' + escapeHtml(matches[m].page.section) + "</span>" +
                    '<div class="search-result-snippet">...' + escapeHtml(matches[m].snippet) + "...</div></div>";
            }
        }
        body.innerHTML = html;
    }

    function init() {
        var themeBtn = document.getElementById("theme-toggle-btn");
        function updateThemeBtn() {
            if (!themeBtn) return;
            themeBtn.textContent = state.theme === "dark" ? "☀ Light Mode" : "🌙 Dark Mode";
        }
        updateThemeBtn();

        if (themeBtn) {
            themeBtn.addEventListener("click", function () {
                state.theme = state.theme === "dark" ? "light" : "dark";
                document.documentElement.setAttribute("data-theme", state.theme);
                safeSetTheme(state.theme);
                updateThemeBtn();
            });
        }

        var searchInput = document.getElementById("global-search-input");
        if (searchInput) {
            searchInput.addEventListener("input", function () {
                renderSearch(searchInput.value);
            });
        }

        window.addEventListener("hashchange", function () {
            if (searchInput) searchInput.value = "";
            var target = (window.location.hash || "#index").slice(1);
            renderPage(target);
        });

        var initial = (window.location.hash || "#index").slice(1);
        renderPage(initial);
    }

    if (document.readyState === "loading") {
        document.addEventListener("DOMContentLoaded", init);
    } else {
        init();
    }
})();
