(() => {
  "use strict";
  const leaseMs = 30000;
  let active = null;
  let observer = null;
  let expiry = 0;
  const shadowRoots = new Set();
  const finiteRect = r => [r.left, r.top, r.right, r.bottom].every(Number.isFinite);
  const contains = (r, x, y) => r[0] <= x && r[1] <= y && r[2] > x && r[3] > y;
  const parentOf = e => e.assignedSlot || e.parentElement || e.getRootNode()?.host || null;
  const viewportSize = () => active?.viewportSize || [innerWidth, innerHeight];

  function end() {
    clearTimeout(expiry);
    if (active?.frameId != null) cancelAnimationFrame(active.frameId);
    clearTimeout(active?.checkTimer);
    observer?.disconnect();
    observer = null;
    for (const root of shadowRoots) root.removeEventListener("scroll", invalidate, true);
    shadowRoots.clear();
    removeEventListener("scroll", invalidate, true);
    removeEventListener("resize", invalidate);
    removeEventListener("pagehide", invalidate);
    visualViewport?.removeEventListener("resize", invalidate);
    visualViewport?.removeEventListener("scroll", invalidate);
    active = null;
  }

  function invalidate() {
    if (!active) return;
    const sessionId = active.sessionId;
    const frozen = active.frozen;
    end();
    chrome.runtime.sendMessage({type: "invalidated", sessionId, frozen}).catch(() => {});
  }

  // Mutations elsewhere can reflow the hit. Validate once per frame, or before
  // accepting another point so it cannot overwrite a stale frozen hit.
  function scheduleCheck() {
    if (typeof requestAnimationFrame !== "function") return checkGeometry();
    // An occluded tab may stop delivering animation frames during a frozen capture.
    if (active.dirty && active.checkTimer == null) {
      active.checkTimer = setTimeout(() => {
        active.checkTimer = null;
        if (active.dirty) checkGeometry();
      }, 50);
    }
    if (active.frameId == null) {
      active.frameId = requestAnimationFrame(() => {
        active.frameId = null;
        active.measurement = null;
        if (active.dirty) checkGeometry();
      });
    }
  }

  function checkGeometry() {
    const hit = active.hit;
    active.dirty = false;
    clearTimeout(active.checkTimer);
    active.checkTimer = null;
    active.measurement = null;
    try {
      if (hitElement(...hit.point) !== hit.element) return invalidate();
      const current = candidates(hit.element, ...hit.point);
      if (current.page !== hit.page || current.candidates.length !== hit.path.length ||
          current.candidates.some((r, i) => differs(r, hit.path[i], 0.01)) ||
          (hit.frame && differs(frameMatrix(hit.element), hit.frame, 0.01))) invalidate();
    } catch { invalidate(); }
  }

  function begin(message) {
    if (active?.sessionId !== message.sessionId) {
      end();
      active = {sessionId: message.sessionId, frozen: message.frozen};
      observer = new MutationObserver(() => {
        if (!active?.hit) return;
        active.dirty = true;
        scheduleCheck();
      });
      observer.observe(document, {childList: true, subtree: true, attributes: true, characterData: true});
      addEventListener("scroll", invalidate, {capture: true, passive: true});
      addEventListener("resize", invalidate);
      addEventListener("pagehide", invalidate);
      visualViewport?.addEventListener("resize", invalidate);
      visualViewport?.addEventListener("scroll", invalidate);
    }
    clearTimeout(expiry);
    expiry = setTimeout(invalidate, leaseMs);
  }

  const coordinates = r => [r.left, r.top, r.right, r.bottom];
  const intersect = (a, b) => [Math.max(a[0], b[0]), Math.max(a[1], b[1]),
    Math.min(a[2], b[2]), Math.min(a[3], b[3])];
  const union = (a, b) => [Math.min(a[0], b[0]), Math.min(a[1], b[1]),
    Math.max(a[2], b[2]), Math.max(a[3], b[3])];
  const differs = (a, b, tolerance) => a.some((v, i) => Math.abs(v - b[i]) > tolerance);
  const widget = e => /^(BUTTON|INPUT|TEXTAREA|SELECT|OPTION)$/.test(e.tagName) ||
    e.isContentEditable || /^(button|checkbox|switch|radio|slider|textbox)$/.test(e.getAttribute?.("role"));

  const control = e => widget(e) || /^(VIDEO|AUDIO|IMG|CANVAS|IFRAME|FRAME|OBJECT|EMBED|SVG)$/i.test(e.tagName);

  // Clip descendants at the scrollport, keeping the container's own border selectable.
  function childClip(e, style, bounds, clip) {
    const clipX = style.overflowX && style.overflowX !== "visible";
    const clipY = style.overflowY && style.overflowY !== "visible";
    if ((!clipX && !clipY) || style.display === "inline" || e === document.documentElement) return clip;
    const [l, t, r, b] = bounds;
    const sx = (r - l) / e.offsetWidth, sy = (b - t) / e.offsetHeight;
    const left = l + e.clientLeft * sx, top = t + e.clientTop * sy;
    const area = [left, top, left + e.clientWidth * sx, top + e.clientHeight * sy];
    if (!area.every(Number.isFinite) || area[2] <= left || area[3] <= top) return clip;
    return intersect(clip, [clipX ? left : clip[0], clipY ? top : clip[1],
      clipX ? area[2] : clip[2], clipY ? area[3] : clip[3]]);
  }

  // Measure text nodes only. Selecting an element would put its full border box back
  // in the Range. Never change the page selection or serialize any text.
  function textFragments(owner, clip) {
    const nodes = [];
    let visited = 0, units = 0;
    function collect(parent) {
      if (parent.childNodes.length > 32 - visited) return false;
      for (const node of parent.childNodes) {
        if (++visited > 32) return false;
        if (node.nodeType === 3) {
          units += node.length;
          if (units > 4096) return false;
          if (node.length) nodes.push(node);
        } else if (node.nodeType === 1 && !control(node) && node.tagName !== "BR") {
          const style = getComputedStyle(node);
          if (style.visibility === "hidden" || style.opacity === "0") continue;
          if (style.display === "inline" || style.display === "contents") {
            if (!collect(node)) return false;
          }
        }
      }
      return true;
    }
    if (!collect(owner) || !nodes.length) return [];
    const range = document.createRange();
    const fragments = [];
    let count = 0;
    for (const node of nodes) {
      range.selectNodeContents(node);
      const list = range.getClientRects();
      if ((count += list.length) > 64) return [];
      for (const r of list) {
        if (!finiteRect(r)) continue;
        const box = intersect(coordinates(r), clip);
        if (box[2] > box[0] && box[3] > box[1]) fragments.push(box);
      }
    }
    return fragments;
  }

  function textCandidates(fragments, x, y, add, inline) {
    const hit = fragments.find(r => contains(r, x, y));
    if (!hit) return;
    // Join adjacent inline runs, including mixed font sizes, without spanning columns.
    const height = hit[3] - hit[1];
    const row = fragments.filter(r => Math.min(hit[3], r[3]) - Math.max(hit[1], r[1]) >=
      Math.min(height, r[3] - r[1]) * 0.5).sort((a, b) => a[0] - b[0]);
    let line = hit;
    const index = row.indexOf(hit);
    for (let i = index - 1; i >= 0 && row[i][2] >= line[0] - height; --i) line = union(line, row[i]);
    for (let i = index + 1; i < row.length && row[i][0] <= line[2] + height; ++i) line = union(line, row[i]);
    // Retain useful inline targets (e.g. a linked phrase or a bold list label)
    // without turning every one-character styling span into a separate stop.
    if (inline) {
      // The bounding box of a wrapped link also covers its neighbouring prose.
      const runs = inline.runs ??= inline.element.getClientRects();
      if (runs.length <= 64) {
        for (const run of runs) {
          const phrase = intersect(coordinates(run), line);
          if (!contains(phrase, x, y)) continue;
          if (inline.element.tagName === "A" || phrase[2] - phrase[0] >= 3 * height) add(phrase);
          break;
        }
      }
    }
    add(line);
    if (row.length !== fragments.length) add(fragments.reduce(union));
  }

  function measure(element) {
    const [width, height] = viewportSize();
    const boxes = [];
    for (let e = element, depth = 0; e && depth < 256; e = parentOf(e), ++depth) {
      const r = e.getBoundingClientRect();
      if (!finiteRect(r)) continue;
      const style = e.tagName ? getComputedStyle(e) : {};
      boxes.push({element: e, raw: coordinates(r), display: style.display, style});
    }
    let clip = [0, 0, width, height];
    for (let i = boxes.length - 1; i >= 0; --i) {
      const box = boxes[i];
      // Viewport-fixed descendants escape ordinary ancestor scrollports.
      if (box.style.position === "fixed" && box.element.offsetParent === null) clip = [0, 0, width, height];
      box.rect = intersect(box.raw, clip);
      clip = childClip(box.element, box.style, box.raw, clip);
      box.content = intersect(box.rect, clip);
    }

    let first = boxes.findIndex(b => widget(b.element));
    if (first < 0) first = boxes.findIndex(b => control(b.element));
    if (first < 0 || element instanceof HTMLIFrameElement || element instanceof HTMLFrameElement) first = 0;
    const owner = boxes.find(b => b.display !== "inline" && b.display !== "contents");
    let fragments = [];
    if (owner && owner.element.childNodes && !control(boxes[first].element) &&
        !/^(HTML|BODY)$/.test(owner.element.tagName) && owner.style.visibility !== "hidden" &&
        owner.style.opacity !== "0" && !owner.style.writingMode?.startsWith("vertical")) {
      try { fragments = textFragments(owner.element, owner.content); } catch { /* Keep element candidates. */ }
    }

    // Only one local layout group. A hit in the gutter still gets the original container.
    const layout = boxes.find((b, i) => i >= first && /^(inline-)?(grid|flex)$/.test(b.display));
    const items = [];
    if (layout && !control(layout.element) && layout.element.childNodes.length <= 32) {
      if (layout === owner) items.push(...fragments);
      for (const child of layout.element.childNodes) {
        if (child.nodeType !== 1) continue;
        const r = child.getBoundingClientRect();
        if (!finiteRect(r)) continue;
        const item = intersect(coordinates(r), layout.content);
        if (item[2] <= item[0] || item[3] <= item[1]) continue;
        const style = getComputedStyle(child);
        if (style.visibility !== "hidden" && style.opacity !== "0") items.push(item);
      }
    }
    return {element, width, height, boxes, first, fragments, layout, items};
  }

  function candidates(element, x, y) {
    const [width, height] = viewportSize();
    let data = active.measurement;
    if (data?.element !== element || data.width !== width || data.height !== height ||
        performance.now() >= data.expires) {
      data = measure(element);
      if (typeof requestAnimationFrame === "function") {
        // CSS changes need not trigger the observer, and occluded tabs can suspend frames.
        data.expires = performance.now() + 16;
        active.measurement = data;
        scheduleCheck();
      }
    }
    const path = [];
    let page = false;
    function add(rect) {
      if (path.length >= 64 || !contains(rect, x, y) || (rect[2] - rect[0]) * (rect[3] - rect[1]) <= 25) return;
      const previous = path.at(-1);
      if (previous && (rect[0] > previous[0] || rect[1] > previous[1] || rect[2] < previous[2] || rect[3] < previous[3])) return;
      if (!previous || differs(rect, previous, 0.5)) path.push(rect);
    }
    const inline = data.fragments.length && data.boxes.find(b => b.display === "inline" &&
      /^(A|STRONG|B|EM|CODE|KBD|MARK)$/.test(b.element.tagName));
    textCandidates(data.fragments, x, y, add, inline);
    for (let i = data.first; i < data.boxes.length && path.length < 64; ++i) {
      const box = data.boxes[i];
      if (box === data.layout && data.items.some(r => contains(r, x, y))) add(data.items.reduce(union));
      add(box.rect);
      const e = box.element, r = box.raw;
      if (e === document.documentElement && r[0] <= 0 && r[1] <= 0 && r[2] + 0.5 >= e.clientWidth &&
          r[3] + 0.5 >= e.clientHeight && path.length && !differs(path.at(-1), box.rect, 0.5)) page = true;
    }
    return {candidates: path, page};
  }

  function frameMatrix(frame) {
    const rect = frame.getBoundingClientRect();
    let matrix = new DOMMatrix();
    for (let e = frame; e; e = parentOf(e)) {
      const transform = getComputedStyle(e).transform;
      const local = new DOMMatrix(transform === "none" ? undefined : transform);
      if (!local.is2D) throw new Error("unsupported_frame_transform");
      matrix = local.multiply(matrix);
    }
    const w = frame.offsetWidth, h = frame.offsetHeight;
    if (!w || !h) throw new Error("empty_frame");
    const xs = [0, matrix.a * w, matrix.c * h, matrix.a * w + matrix.c * h];
    const ys = [0, matrix.b * w, matrix.d * h, matrix.b * w + matrix.d * h];
    const sx = rect.width / (Math.max(...xs) - Math.min(...xs));
    const sy = rect.height / (Math.max(...ys) - Math.min(...ys));
    const a = matrix.a * sx, b = matrix.b * sy, c = matrix.c * sx, d = matrix.d * sy;
    const tx = rect.left - Math.min(...xs) * sx + a * frame.clientLeft + c * frame.clientTop;
    const ty = rect.top - Math.min(...ys) * sy + b * frame.clientLeft + d * frame.clientTop;
    const result = [a, b, c, d, tx, ty];
    if (!result.every(Number.isFinite) || Math.abs(a * d - b * c) < 0.0001) throw new Error("invalid_frame_transform");
    return result;
  }

  function hitElement(x, y) {
    let element = document.elementFromPoint(x, y);
    for (let depth = 0; depth < 64 && element?.shadowRoot; ++depth) {
      const child = element.shadowRoot.elementFromPoint(x, y);
      if (!shadowRoots.has(element.shadowRoot)) {
        observer?.observe(element.shadowRoot, {childList: true, subtree: true, attributes: true, characterData: true});
        shadowRoots.add(element.shadowRoot);
        element.shadowRoot.addEventListener("scroll", invalidate, {capture: true, passive: true});
      }
      if (!child || child === element) break;
      element = child;
    }
    return element;
  }

  async function inspect(message) {
    begin(message);
    if (active.dirty) {
      checkGeometry();
      if (!active) throw new Error("geometry_invalidated");
    }
    // The verified native viewport retains fractions lost by integer innerWidth at high zoom.
    active.viewportSize = Array.isArray(message.viewportSize) && message.viewportSize.length === 2 &&
      message.viewportSize.every((v, i) => Number.isFinite(v) && v > 0 &&
        Math.abs(v - [innerWidth, innerHeight][i]) <= 16) ? message.viewportSize : null;
    const [width, height] = viewportSize();
    const [x, y] = message.point;
    if (!Number.isFinite(x) || !Number.isFinite(y) || x < 0 || y < 0 || x >= width || y >= height) {
      throw new Error("outside_viewport");
    }
    const element = hitElement(x, y);
    if (!element) throw new Error("empty_hit");
    const {candidates: path, page} = candidates(element, x, y);
    if (!path.length) throw new Error("empty_hit");
    active.hit = {element, point: [x, y], path, page};
    if (element instanceof HTMLIFrameElement || element instanceof HTMLFrameElement) {
      try {
        const matrix = frameMatrix(element);
        let index = -1;
        for (let i = 0; i < window.length; ++i) if (window[i] === element.contentWindow) { index = i; break; }
        if (index < 0) throw new Error("frame_not_authorized");
        active.hit.frame = matrix;
        return {candidates: path, page, frame: {index, matrix}, metrics: metrics()};
      } catch (error) {
        if (!["unsupported_frame_transform", "empty_frame", "frame_not_authorized"].includes(error.message)) throw error;
      }
    }
    // Canvas/PDF plug-ins expose their containing DOM box only.
    return {candidates: path, page, metrics: metrics()};
  }

  function metrics() {
    return {width: innerWidth, height: innerHeight, dpr: devicePixelRatio,
      screen: typeof screen === "undefined" ? undefined :
        [screen.availLeft, screen.availTop, screen.availLeft + screen.availWidth, screen.availTop + screen.availHeight],
      visualScale: visualViewport?.scale || 1, offsetX: visualViewport?.offsetLeft || 0,
      offsetY: visualViewport?.offsetTop || 0};
  }

  function getFocusedFrame() {
    let activeEl = null;
    try {
      activeEl = document.activeElement;
      while (activeEl && activeEl.shadowRoot && activeEl.shadowRoot.activeElement) {
        activeEl = activeEl.shadowRoot.activeElement;
      }
    } catch {}
    const hasFocus = typeof document.hasFocus === "function" ? document.hasFocus() : true;
    if (activeEl instanceof HTMLIFrameElement || activeEl instanceof HTMLFrameElement) {
      let index = -1;
      for (let i = 0; i < window.length; ++i) {
        if (window[i] === activeEl.contentWindow) { index = i; break; }
      }
      let matrix = null;
      try {
        matrix = frameMatrix(activeEl);
      } catch {}
      return {hasFocus, isIframe: true, index, matrix};
    }
    return {hasFocus, isIframe: false};
  }

  // Per-document object identity, without retaining removed editors or reading unselected text.
  const selectionNodes = new WeakMap();
  let nextSelectionNode = 0;
  function selectionNodeId(node) {
    if (!selectionNodes.has(node)) selectionNodes.set(node, ++nextSelectionNode);
    return selectionNodes.get(node);
  }

  function readSelection() {
    if (!document.hasFocus()) return {status: "target_changed"};
    let activeEl = null;
    let focusedRoot = null;
    try {
      activeEl = document.activeElement;
      while (activeEl && activeEl.shadowRoot && activeEl.shadowRoot.activeElement) {
        focusedRoot = activeEl.shadowRoot;
        activeEl = focusedRoot.activeElement;
      }
    } catch {}

    if (activeEl instanceof HTMLIFrameElement || activeEl instanceof HTMLFrameElement) {
      return {status: "target_changed"};
    }

    const isInput = activeEl instanceof HTMLInputElement || activeEl?.tagName?.toLowerCase() === "input";
    if (isInput) {
      const type = (activeEl.type || "").toLowerCase();
      if (type === "password" || activeEl.hasAttribute("data-private") ||
          /password/i.test(activeEl.autocomplete || "")) {
        return {status: "secure_field"};
      }
    }

    const isTextInput = isInput && /^(?:text|search|url|tel|email)$/i.test(activeEl.type || "text");
    const isTextArea = activeEl instanceof HTMLTextAreaElement || activeEl?.tagName?.toLowerCase() === "textarea";
    if (isTextInput || isTextArea) {
      let start = undefined, end = undefined;
      try {
        start = activeEl.selectionStart;
        end = activeEl.selectionEnd;
      } catch {}
      if (typeof start !== "number" || typeof end !== "number") {
        return {status: "unsupported_control"};
      }
      if (start === end) {
        return {status: "no_selection"};
      }
      if (end - start > 100000) {
        return {status: "text_too_long"};
      }
      const val = activeEl.value || "";
      const text = val.slice(start, end);
      if (!text || !/\S/.test(text)) {
        return {status: "no_selection"};
      }
      if (text.length > 100000) {
        return {status: "text_too_long"};
      }
      const selectionKey = activeEl.readOnly || activeEl.disabled ? undefined
        : [selectionNodeId(activeEl), start, end].join(":");
      return {status: "success", text, rectangles: null, selectionKey};
    }

    // A document-level range can collapse at the shadow host even though the
    // focused editor has a selection. Read both endpoints from its own root.
    let sel;
    try {
      sel = focusedRoot && activeEl?.isContentEditable
        ? focusedRoot.getSelection()
        : window.getSelection();
    } catch {
      return {status: "unsupported_range"};
    }
    if (!sel) return {status: "unsupported_range"};
    if (sel.rangeCount === 0 || sel.isCollapsed) {
      return {status: "no_selection"};
    }
    if (sel.rangeCount > 1) {
      return {status: "unsupported_range"};
    }
    let range;
    try {
      range = sel.getRangeAt(0);
    } catch {
      return {status: "unsupported_range"};
    }
    if (!range || range.collapsed) {
      return {status: "unsupported_range"};
    }

    let nodeCount = 0;
    let estimatedLength = 0;
    if (!range.startContainer || !range.endContainer || !range.commonAncestorContainer) {
      return {status: "unsupported_range"};
    }
    if (range.startContainer.nodeType === 3 && range.startContainer === range.endContainer) {
      nodeCount = 1;
      estimatedLength = Math.max(0, range.endOffset - range.startOffset);
      if (estimatedLength > 100000) {
        return {status: "text_too_long"};
      }
    } else if (typeof document.createTreeWalker === "function" && range.commonAncestorContainer) {
      try {
        let filterCount = 0;
        const walker = document.createTreeWalker(
          range.commonAncestorContainer,
          NodeFilter.SHOW_ALL,
          {
            acceptNode(node) {
              filterCount++;
              if (filterCount > 4096) {
                const limitErr = new Error("NODE_FILTER_LIMIT_EXCEEDED");
                limitErr.code = "NODE_FILTER_LIMIT_EXCEEDED";
                throw limitErr;
              }
              try {
                if (range.intersectsNode && !range.intersectsNode(node)) return NodeFilter.FILTER_REJECT;
              } catch {}
              return NodeFilter.FILTER_ACCEPT;
            }
          }
        );
        let curr = walker.currentNode;
        while (curr) {
          nodeCount++;
          if (nodeCount > 4096) {
            return {status: "unsupported_range"};
          }
          if (curr.nodeType === 3 /* Node.TEXT_NODE */) {
            let nodeLength = curr.nodeValue ? curr.nodeValue.length : 0;
            if (curr === range.startContainer) {
              nodeLength = Math.max(0, nodeLength - range.startOffset);
            } else if (curr === range.endContainer) {
              nodeLength = Math.min(nodeLength, range.endOffset);
            }
            estimatedLength += nodeLength;
            if (estimatedLength > 100000) {
              return {status: "unsupported_range"};
            }
          }
          curr = walker.nextNode();
        }
      } catch {
        return {status: "unsupported_range"};
      }
    } else {
      return {status: "unsupported_range"};
    }

    // Selection serializes visible text (including paragraph breaks); Range includes hidden nodes.
    const text = sel.toString();
    if (!text || !/\S/.test(text)) {
      return {status: "no_selection"};
    }
    if (text.length > 100000) {
      return {status: "text_too_long"};
    }

    let rects = null;
    if (text.length <= 4096 && nodeCount <= 128 && typeof range.getClientRects === "function") {
      try {
        const clientRects = Array.from(range.getClientRects());
        const valid = clientRects.filter(r =>
          Number.isFinite(r.left) && Number.isFinite(r.top) &&
          Number.isFinite(r.right) && Number.isFinite(r.bottom) &&
          r.right > r.left && r.bottom > r.top
        );
        if (valid.length > 0) {
          rects = valid.slice(0, 64).map(r => [r.left, r.top, r.right, r.bottom]);
        }
      } catch {}
    }
    const selectionKey = activeEl?.isContentEditable &&
      activeEl.contains(range.startContainer) && activeEl.contains(range.endContainer)
      ? [selectionNodeId(activeEl), selectionNodeId(range.startContainer), range.startOffset,
          selectionNodeId(range.endContainer), range.endOffset].join(":")
      : undefined;
    return {status: "success", text, rectangles: rects, selectionKey};
  }

  chrome.runtime.onMessage.addListener((message, sender, reply) => {
    if (sender.id !== chrome.runtime.id || !["begin", "inspect", "end", "metrics", "route", "get_focused_frame", "read_selection"].includes(message?.type)) return;
    if (message.type === "get_focused_frame") {
      reply(getFocusedFrame()); return;
    }
    if (message.type === "read_selection") {
      reply(readSelection()); return;
    }
    if (message.type === "end") {
      if (active?.sessionId === message.sessionId) end();
      reply({ended: true}); return;
    }
    if (message.type === "route") {
      let index = -1;
      if (parent !== window) for (let i = 0; i < parent.length; ++i) if (parent[i] === window) { index = i; break; }
      reply({index}); return;
    }
    if (message.type === "metrics") { reply(metrics()); return; }
    if (typeof message.sessionId !== "string" || message.sessionId.length > 64) return;
    if (message.type === "begin" && message.lease) {
      if (active?.sessionId === message.sessionId) { clearTimeout(expiry); expiry = setTimeout(invalidate, leaseMs); }
      reply({renewed: !!active}); return;
    }
    if (!Array.isArray(message.point)) return;
    inspect(message).then(reply, error => reply({status: error.message}));
    return true;
  });
})();
