() => {
  // Read-only: one style pass, no DOM changes, so it can be run again on the same page.
  const SP = '\u0001', CELL = '\u0002', NS = 'http://www.w3.org/1999/xhtml', T0 = performance.now();
  // Named form fields and images (name="action", "closest", "title") hide the normal properties of a form or of
  // document, so everything is read through the prototypes.
  const EP = Element.prototype, NP = Node.prototype, DP = Document.prototype;
  const prop = (P, k) => { const g = Object.getOwnPropertyDescriptor(P, k).get; return n => g.call(n); };
  const textOf = prop(NP, 'textContent'), kidsOf = prop(NP, 'childNodes'), typeOf = prop(NP, 'nodeType'), parentOf = prop(NP, 'parentElement');
  const tagOf = prop(EP, 'tagName'), nsOf = prop(EP, 'namespaceURI'), shadowOf = prop(EP, 'shadowRoot'), innerOf = prop(HTMLElement.prototype, 'innerText');
  const elementsOf = prop(HTMLFormElement.prototype, 'elements');
  const is = (n, q) => EP.matches.call(n, q), up = (n, q) => EP.closest.call(n, q), has = (n, q) => !!EP.querySelector.call(n, q);
  const all$ = q => [...DP.querySelectorAll.call(document, q)];
  const body = prop(DP, 'body')(document), url = prop(DP, 'URL')(document), baseUrl = prop(NP, 'baseURI')(document), title = prop(DP, 'title')(document);
  const sorry = /^https?:\/\/([^\/]+\.)?google\.[a-z.]+(:\d+)?\/sorry(\/|$|\?)/i.test(url);
  if (!body) return {title: title || '', html: '', chars: 0, forms: 0, challenge: sorry};
  const SKIP = new Set('SCRIPT STYLE NOSCRIPT TEMPLATE IFRAME FRAME OBJECT EMBED CANVAS VIDEO AUDIO MAP DIALOG INPUT SELECT TEXTAREA DATALIST PROGRESS METER'.split(' '));
  const CHROME = 'nav,aside,footer,[role=navigation],[role=banner],[role=complementary],[role=contentinfo]';
  const WIKI = '.mw-editsection,.navbox,.printfooter,.catlinks,.mw-jump-link,.noprint,sup.reference';
  const JUNK = /(^|[-_ ])(ad|ads|advert|advertisement|cookie|cookies|consent|gdpr|popup|modal|newsletter|share|sharing|social|sponsor|sponsored|promo|sidebar|comments?|breadcrumbs?|related|subscribe|taboola|outbrain)([-_ ]|$)/i;
  const MODAL = 'dialog,[role=dialog],[role=alertdialog],[aria-modal=true]';
  const OPEN = /(^|\s)(mf-section-\d+|collapsible-block|mw-collapsible-content)(\s|$)/;
  const esc = s => String(s).replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;').replace(/"/g, '&quot;');
  const at = (n, a) => EP.getAttribute.call(n, a) || '';
  const px = v => parseFloat(v) || 0;
  const http = (u, base) => { try { u = new URL(u, base || baseUrl); return /^https?:$/.test(u.protocol) ? u.href : ''; } catch (e) { return ''; } };
  const clean = s => (s || '').replace(/\s+/g, ' ').trim();
  const cut = (s, n) => [...s.slice(0, 2 * n)].slice(0, n).join('');  // by character, so that an emoji is never halved
  const pageLen = clean(innerOf(body)).length;

  // ---- forms: emitted on their own (controls only), wherever they are on the page
  const TEXT = /^(text|search|email|url|number|tel|date|time|month|week|datetime-local|textarea)$/;
  const boxed = i => EP.getClientRects.call(i).length > 0;
  const shown = i => boxed(i) && getComputedStyle(i).visibility === 'visible';
  const label = i => {
    const l = i.labels && i.labels[0];
    const own = l ? clean([...l.childNodes].filter(c => !c.contains(i)).map(c => c.textContent).join(' ')) : '';
    const by = at(i, 'aria-labelledby').split(/\s+/).map(d => d && DP.getElementById.call(document, d)).filter(Boolean).map(e => e.textContent).join(' ');
    return cut(own || clean(by) || clean(at(i, 'aria-label')) || clean(at(i, 'placeholder')) || clean(at(i, 'title')), 60);
  };
  const formHtml = f => {
    const act = http(at(f, 'action') || url), me = at(f, 'method').toLowerCase();
    const ctl = [...elementsOf(f)].filter(i => !i.matches(':disabled,fieldset,output,object')).map(i => ({i, ty: i.type}));
    if (!act || me === 'dialog' || ctl.some(c => c.ty === 'password' || c.ty === 'file')) return null;
    const texts = ctl.filter(c => TEXT.test(c.ty) && c.i.name), vis = texts.filter(c => shown(c.i));
    const search = !!up(f, '[role=search],search') || texts.some(c => c.ty === 'search' || /^(q|s|p|k|wd|query|keywords?|search.*)$/i.test(c.i.name.split(/[$:.]/).pop().replace(/^txt/i, '')));
    if (me === 'post' && !search) return null;  // the reader sends POST without this browser's cookies
    if (!texts.length || vis.length > 8 || (!vis.length && !search)) return null;
    const one = (vis.length || texts.length) === 1;
    let h = '', submits = 0;
    for (const {i, ty} of ctl) {
      const nm = ' name="' + esc(i.name || '') + '"', la = ' aria-label="' + esc(label(i)) + '"';
      if (ty === 'submit' || ty === 'image') {
        if (submits && (one || !shown(i))) continue;  // like Enter in a browser: only the default button
        submits++;
        h += '<button type="submit"' + (ty === 'submit' ? nm : '') + ' value="' + esc(i.value || '') + '">' + esc(clean(i.tagName === 'BUTTON' ? i.innerText : i.value) || at(i, 'aria-label') || (search ? 'Search' : 'Submit')) + '</button>';
      } else if (!i.name) {
        continue;
      } else if (ty === 'hidden' || (TEXT.test(ty) && vis.length && !shown(i))) {
        h += '<input type="hidden"' + nm + ' value="' + esc(i.value) + '">';
      } else if (ty === 'textarea' && !search) {
        h += '<textarea' + nm + la + '>' + esc(i.value) + '</textarea>';
      } else if (TEXT.test(ty)) {
        h += '<input type="' + (search ? 'search' : ty) + '"' + nm + la + (i.maxLength > 0 ? ' maxlength="' + i.maxLength + '"' : '') + ' value="' + esc(i.value) + '">';
      } else if (ty === 'checkbox' || ty === 'radio') {
        h += '<input type="' + ty + '"' + nm + la + ' value="' + esc(i.value) + '"' + (i.checked ? ' checked' : '') + '>';
      } else if (ty === 'select-one') {
        const o = [...i.options], keep = o.slice(0, 60);
        if (i.selectedIndex >= 60) keep[59] = o[i.selectedIndex];
        h += '<select' + nm + la + '>' + keep.map(x => '<option value="' + esc(x.value) + '"' + (x.selected ? ' selected' : '') + '>' + esc(clean(x.text)) + '</option>').join('') + '</select>';
      }
    }
    return {f, search, vis: vis.length > 0, html: '<form method="' + (me === 'post' ? 'post' : 'get') + '" action="' + esc(act) + '" aria-label="' + esc(clean(at(f, 'aria-label')) || (search ? 'Search' : '')) + '">' + h + '</form>'};
  };
  const seen = new Set();
  const forms = all$('form').map(f => { try { return formHtml(f); } catch (e) { return null; } })
    .filter(x => x && !seen.has(x.html) && seen.add(x.html)).sort((a, b) => b.search - a.search || b.vis - a.vis).slice(0, 6);
  // The text of a small kept form (field captions) is not repeated. A form that wraps page content is read as text too.
  const quiet = new Set(forms.map(x => x.f).filter(f => { const l = clean(innerOf(f)).length; return l < 400 && l <= pageLen / 2 && !has(f, 'h1,h2,h3,p,article,main'); }));
  const boxes = new Set();  // removed dialogs and cookie boxes
  let feed = false;         // a list of posts: see below
  const META = /(^|[-_ ])(footer|tags|rating|emotions|toolbar|userinfo|user|author|meta|views|read-?more)([-_ ]|$)/i;

  // ---- text: flat list of <h1-6>/<p>/<li> with only <a> and <img> inside
  const render = (root, strict) => {
    const out = [];
    let cur = '', tag = 'p', link = '', li = false, data = false, chars = 0;
    const flush = () => {
      const s = (link ? cur + '</a>' : cur)
        .replace(/<a [^>]*>[\s\u0001\u0002]*<\/a>/g, SP)
        .replace(/[\s\u0001]*\u0002[\s\u0001\u0002]*/g, ' | ')
        .replace(/<\/a>\s*\u0001[\s\u0001]*(?=<a )/g, '</a> | ')
        .replace(/\u0001+(?=[,.;:!?)\]])/g, '').replace(/[\s\u0001]+/g, ' ').replace(/^[ |]+|[ |]+$/g, '');
      cur = link ? '<a href="' + esc(link) + '">' : '';
      if (!s) return;
      const t = li && tag === 'p' ? 'li' : tag;
      li = false;
      out.push('<' + t + '>' + s + '</' + t + '>');
    };
    const drop = (n, t, cs) => {
      if (is(n, WIKI)) return true;
      if (!strict || t === 'ARTICLE' || t === 'MAIN') return false;
      if (is(n, CHROME) || (t === 'HEADER' && !up(n, 'article,main,[role=main]'))) return !has(n, 'main,[role=main]');
      // A dialog or cookie box stays only when it holds the real content; its own h1 or its size says nothing.
      if (is(n, MODAL) || (/^(fixed|sticky)$/.test(cs.position) && /cookie|consent|datenschutz|privacy|gdpr/i.test(textOf(n).slice(0, 3000)) &&
          !has(n, 'nav,[role=navigation],[role=banner],[role=search]'))) {
        if (has(n, 'article,main,[role=main]')) return false;
        boxes.add(n);
        return true;
      }
      return JUNK.test(at(n, 'id') + ' ' + at(n, 'class')) && !has(n, 'article,main,[role=main],h1') && textOf(n).length < Math.max(pageLen * 0.4, 400);
    };
    const walk = (n, pcs) => {
      if (chars > 220000 || performance.now() - T0 > 8000) return;
      const nt = typeOf(n);
      if (nt === 3) {
        if (pcs.visibility !== 'visible') return;
        const s = n.nodeValue.replace(/[\u0000-\u0008\u000b\u000c\u000e-\u001f]/g, '');
        chars += s.trim().length;
        if (/^pre/.test(pcs.whiteSpace)) s.split('\n').forEach((x, k) => { if (k) flush(); cur += esc(x); });
        else cur += esc(s);
        return;
      }
      if (nt !== 1) return;
      const t = tagOf(n);
      if (nsOf(n) !== NS || SKIP.has(t) || quiet.has(n) || t === 'LABEL' && n.control) return;
      if (t === 'BR') { if (link || tag !== 'p') cur += SP; else flush(); return; }
      if (t === 'BUTTON' && !up(n, 'h1,h2,h3,h4,h5,h6')) return;
      const cs = getComputedStyle(n), d = cs.display;
      if (d === 'none' && !OPEN.test(at(n, 'class'))) return;
      if (cs.position === 'absolute' && parseFloat(cs.width) <= 1 && parseFloat(cs.height) <= 1 && cs.overflowX !== 'visible') return;  // sr-only
      if (at(n, 'aria-hidden') === 'true' && textOf(n).length < 200) return;
      if (n !== root && drop(n, t, cs)) return;
      // In a feed the author, tag and rating rows of every post only bury the text.
      if (feed && up(n, 'article') && !has(n, 'h1,h2,h3') && META.test(at(n, 'class')) && textOf(n).length < 300) return;
      // comment counter: a heading of its own, or a number link next to the title
      if (feed && (/^H[1-6]$/.test(t) && /^\d*$/.test(clean(textOf(n))) || t === 'A' && /^\d+$/.test(clean(textOf(n))) && up(n, 'h1,h2,h3,h4'))) return;
      if (t === 'IMG') {
        const lazy = [at(n, 'data-src'), at(n, 'data-original'), at(n, 'data-lazy-src')].map(s => s && !/[{}]/.test(s) && http(s)).find(Boolean);
        const src = lazy || [n.currentSrc, at(n, 'src'), (at(n, 'srcset') || at(n, 'data-srcset')).trim().split(/\s+/)[0].replace(/,+$/, '')].map(s => s && http(s)).find(Boolean);
        const real = src && src === n.currentSrc;  // a placeholder's own size says nothing about the picture
        const w = parseInt(at(n, 'width'), 10) || real && n.naturalWidth, h = parseInt(at(n, 'height'), 10) || real && n.naturalHeight;
        if (!src || (w && w < 40) || (h && h < 40)) return;
        const tagHtml = '<img src="' + esc(src) + '" alt="' + esc(cut(clean(at(n, 'alt')), 120)) + '">';
        const shownW = feed && link ? EP.getBoundingClientRect.call(n).width : 0;
        if (shownW && shownW < 80) return;
        // Pictures are not loaded here, so their size is often unknown: in a feed every one that is left is a picture.
        if (link && !feed) cur += SP + tagHtml + SP; else { flush(); out.push(tagHtml); }
        return;
      }
      const head = /^H[1-6]$/.test(t);
      let k = 'block';
      if (!head && t !== 'P') {
        if (d === 'contents' || /^(inline|ruby)/.test(d)) k = 'inline';
        else if (d === 'table-cell') k = 'cell';
        else if (/flex$/.test(pcs.display) && !/^column/.test(pcs.flexDirection) || t === 'LI' && cs.cssFloat !== 'none') k = 'side';
      }
      const inl = k === 'inline', gap = data && k === 'cell' ? CELL : SP;
      const saved = [tag, li, data];
      if (k === 'block') { flush(); if (head) tag = t.toLowerCase(); if (t === 'LI') li = cs.listStyleType !== 'none'; if (t === 'TABLE') data = has(n, 'th'); }
      else if (!inl || px(cs.paddingLeft) + px(cs.marginLeft) >= 4) cur += gap;
      let mine = false;
      if (t === 'A' && !link && !/^#/.test(at(n, 'href')) && (link = http(at(n, 'href') || 'x:'))) { mine = true; cur += '<a href="' + esc(link) + '">'; }
      const sh = shadowOf(n), kids = sh ? kidsOf(sh) : t === 'SLOT' && n.assignedNodes().length ? n.assignedNodes() : kidsOf(n);
      for (const c of kids) walk(c, cs);
      if (mine) { cur += '</a>'; link = ''; }
      if (k === 'block') { flush(); [tag, , data] = saved; li = t === 'LI' ? false : li && saved[1]; }
      else if (!inl || px(cs.paddingRight) + px(cs.marginRight) >= 4) cur += gap;
    };
    walk(root, getComputedStyle(parentOf(root) || root));
    flush();
    return {html: out.join('\n'), chars};
  };

  // ---- content root: one dominant article, else <main>, else the whole page
  const all = render(body, true);
  let best = all, article = false;
  const len = e => textOf(e).length;
  // A candidate must be on screen and not part of a removed dialog, menu or footer.
  const usable = e => boxed(e) && ![...boxes].some(b => NP.contains.call(b, e)) && !up(e, CHROME);
  const main = all$('main,[role=main],#mw-content-text').find(usable);
  if (main) { const r = render(main, true); if (r.chars > 200 && r.chars > all.chars * 0.25) best = r; }
  const arts = all$('article');
  const byP = new Map();
  all$('p').forEach(p => { const e = parentOf(p); byP.set(e, (byP.get(e) || 0) + len(p)); });
  byP.forEach((v, e) => { if (e && e !== body && v > 1000) arts.push(e); });
  const art = arts.filter(usable).reduce((a, e) => !a || len(e) > len(a) ? e : a, null);
  // In a feed every post is an <article> under a heading that links to the post's own page. The longest post must not
  // stand for the whole list, so no single article is picked there.
  const here = url.split('#')[0];
  const linked = e => [...EP.querySelectorAll.call(e, 'h1 a[href],h2 a[href],h3 a[href]')]
    .some(a => { const h = http(at(a, 'href')).split('#')[0]; return h && h !== here; });
  const post = art && up(art, 'article');
  feed = !!post && linked(post) && all$('article').filter(e =>
    !NP.contains.call(post, e) && !NP.contains.call(e, post) && usable(e) && linked(e)).length >= 2;
  if (feed) {  // render again: the first passes did not know that this is a list
    const wasMain = best !== all;
    best = render(wasMain ? main : body, true);
  }
  if (art && !feed) { const r = render(art, true); if (r.chars > 500 && r.chars > best.chars * 0.5) { best = r; article = true; } }
  if (best.chars < 80 && !forms.length) { const r = render(body, false); if (r.chars > best.chars) best = r; }
  const h1 = article && !/<h1>/.test(best.html) && all$('h1').find(h => shown(h) && clean(innerOf(h)) && ![...boxes].some(b => b.contains(h)));
  const head = h1 ? '<h1>' + esc(clean(innerOf(h1))) + '</h1>\n' : '';
  const fh = forms.map(x => x.html).join('\n');
  // Robot check: only reported, never answered. The badge of invisible reCAPTCHA and a widget below a long text do not count.
  const FRAME = 'iframe[src*="/recaptcha/"],iframe[src*="hcaptcha.com"],iframe[src*="challenges.cloudflare.com"],.g-recaptcha,.h-captcha,.cf-turnstile,[name=cf-turnstile-response],#captcha-form,#challenge-form,#challenge-stage';
  const challenge = sorry || best.chars < 1500 && all$(FRAME).some(e => at(e, 'data-size') !== 'invisible' && !up(e, '.grecaptcha-badge') && !/[?&]size=invisible/.test(at(e, 'src')) && shown(at(e, 'type') === 'hidden' ? parentOf(e) || e : e));
  return {title: clean(title), chars: best.chars, forms: forms.length, challenge, html: article ? head + best.html + '\n' + fh : fh + '\n' + best.html};
}
