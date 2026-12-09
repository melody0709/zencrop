(function () {
  "use strict";

  // I18N: 宿主通过 setLanguage 下发 UI 语言；固定文案走本字典，
  // Markdown 命令名/分组名与技术错误保持英文（方案 §10.6）。
  var uiLanguage = "en";
  function t(en, zh) {
    return uiLanguage === "zh" ? zh : en;
  }
  // 记录最近一次错误文案，语言切换时只重设固定提示，不动已渲染正文。
  // previewState 由本脚本维护（unselected/empty/content/error），不能用 DOM 里的 class 判断：
  // 正文允许原始 HTML，用户内容里的同名 class 会被误判成提示节点。
  var previewState = "unselected";
  var lastErrorText = "";
  var toolbarCopyButton = null;
  var toolbarEditButton = null;

  var preview = document.getElementById("preview");
  var previewShell = document.getElementById("preview-shell");
  var currentRecordId = -1;
  var currentSourceMarkdown = "";
  var currentCanonicalSource = "markdown-body-lf";
  var currentOffsetUnit = "utf16-code-unit";
  var currentRevisionSha256 = "";
  var currentBlocks = [];
  var hoveredBlockId = "";
  var selectedBlockId = "";
  var floatingToolbar = null;
  var toolbarBlockId = "";
  var toolbarHovering = false;
  var toolbarHideTimer = 0;
  var currentRenderToken = "";
  var metricsFrame = 0;
  var lastMetricsKey = "";
  var overlayScrollbar = document.getElementById("preview-scrollbar");
  var overlayScrollbarThumb = document.getElementById("preview-scrollbar-thumb");
  var overlayScrollbarHideTimer = 0;
  var overlayScrollbarBoundaryHoverTimer = 0;
  var overlayScrollbarPreviewBoundaryHovered = false;
  var overlayScrollbarNativeBoundaryHovered = false;
  var overlayScrollbarPointerHovered = false;
  var overlayScrollbarDragPointerId = -1;
  var overlayScrollbarDragOffset = 0;
  var activeEditorState = null;
  var pendingDocumentSave = null;
  var transientRenderActive = false;
  var transientUserScrolledBack = false;
  var lastTransientScrollTop = 0;
  var programmaticTransientScrollTarget = -1;
  var previewSelectionGeneration = 0;
  var previewHasSelection = false;

  var kOverlayScrollbarBoundaryWidth = 8;
  var kOverlayScrollbarBoundaryRevealDelay = 180;
  var kOverlayScrollbarHideDelay = 700;

  var renderGeneration = 0;

  function postMessage(message) {
    if (window.chrome && window.chrome.webview) {
      window.chrome.webview.postMessage(message);
    }
  }

  function selectionIsInsidePreview() {
    var selection = window.getSelection();
    if (!selection || selection.rangeCount !== 1 || selection.isCollapsed) return false;
    return !!(preview && preview.contains(selection.getRangeAt(0).commonAncestorContainer));
  }

  function reportPreviewSelectionState(forceEmpty) {
    previewSelectionGeneration += 1;
    previewHasSelection = forceEmpty ? false : selectionIsInsidePreview();
    postMessage({
      type: "previewSelectionState",
      hasSelection: previewHasSelection,
      selectionGeneration: previewSelectionGeneration,
      renderToken: currentRenderToken
    });
  }

  function setActiveEditorState(kind, id, dirty, composing, canSave, pending,
      contentUtf16Units, hasNonWhitespace) {
    var next = {
      kind: String(kind || ""),
      id: String(id || ""),
      renderToken: currentRenderToken,
      dirty: !!dirty,
      composing: !!composing,
      canSave: canSave !== false,
      pending: !!pending,
      contentUtf16Units: Number(contentUtf16Units) || 0,
      hasNonWhitespace: !!hasNonWhitespace
    };
    if (activeEditorState && activeEditorState.kind === next.kind &&
        activeEditorState.id === next.id && activeEditorState.renderToken === next.renderToken &&
        activeEditorState.dirty === next.dirty &&
        activeEditorState.composing === next.composing &&
        activeEditorState.canSave === next.canSave &&
        activeEditorState.pending === next.pending &&
        activeEditorState.contentUtf16Units === next.contentUtf16Units &&
        activeEditorState.hasNonWhitespace === next.hasNonWhitespace) return;
    activeEditorState = next;
    postMessage({
      type: "previewEditorState",
      kind: activeEditorState.kind,
      id: activeEditorState.id,
      renderToken: activeEditorState.renderToken,
      active: true,
      dirty: activeEditorState.dirty,
      composing: activeEditorState.composing,
      canSave: activeEditorState.canSave,
      pending: activeEditorState.pending,
      contentUtf16Units: activeEditorState.contentUtf16Units,
      hasNonWhitespace: activeEditorState.hasNonWhitespace
    });
  }

  function setActiveEditorPending(pending) {
    if (!activeEditorState) return;
    setActiveEditorState(activeEditorState.kind, activeEditorState.id,
      activeEditorState.dirty, activeEditorState.composing,
      activeEditorState.canSave, pending,
      activeEditorState.contentUtf16Units,
      activeEditorState.hasNonWhitespace);
  }

  function clearActiveEditorState() {
    if (!activeEditorState) return;
    postMessage({
      type: "previewEditorState",
      kind: activeEditorState.kind,
      id: activeEditorState.id,
      renderToken: currentRenderToken,
      active: false,
      dirty: false,
      composing: false,
      canSave: false,
      pending: false,
      contentUtf16Units: 0,
      hasNonWhitespace: false
    });
    activeEditorState = null;
  }

  function clearOverlayScrollbarHideTimer() {
    if (!overlayScrollbarHideTimer) return;
    window.clearTimeout(overlayScrollbarHideTimer);
    overlayScrollbarHideTimer = 0;
  }

  function clearOverlayScrollbarBoundaryHoverTimer() {
    if (!overlayScrollbarBoundaryHoverTimer) return;
    window.clearTimeout(overlayScrollbarBoundaryHoverTimer);
    overlayScrollbarBoundaryHoverTimer = 0;
  }

  function isOverlayScrollbarBoundaryHovered() {
    return overlayScrollbarPreviewBoundaryHovered ||
      overlayScrollbarNativeBoundaryHovered;
  }

  function isOverlayScrollbarInteractionActive() {
    return overlayScrollbarDragPointerId !== -1 ||
      overlayScrollbarPointerHovered ||
      isOverlayScrollbarBoundaryHovered();
  }

  function syncOverlayScrollbar() {
    if (!preview || !overlayScrollbar || !overlayScrollbarThumb) return;

    var viewportHeight = preview.clientHeight;
    var contentHeight = preview.scrollHeight;
    var maxScrollTop = Math.max(0, contentHeight - viewportHeight);
    if (viewportHeight <= 0 || maxScrollTop <= 0) {
      clearOverlayScrollbarHideTimer();
      clearOverlayScrollbarBoundaryHoverTimer();
      overlayScrollbarPointerHovered = false;
      cancelOverlayScrollbarDrag();
      overlayScrollbar.classList.remove("is-scrollable");
      overlayScrollbar.classList.remove("is-visible");
      overlayScrollbarThumb.style.height = "0px";
      overlayScrollbarThumb.style.transform = "translateY(0px)";
      return;
    }

    var trackHeight = overlayScrollbar.clientHeight;
    if (trackHeight <= 0) return;
    var thumbHeight = Math.max(24, Math.round(trackHeight * viewportHeight / contentHeight));
    thumbHeight = Math.min(trackHeight, thumbHeight);
    var maxThumbTop = Math.max(0, trackHeight - thumbHeight);
    var thumbTop = maxThumbTop > 0
      ? Math.round(Math.min(maxScrollTop, Math.max(0, preview.scrollTop)) / maxScrollTop * maxThumbTop)
      : 0;

    overlayScrollbar.classList.add("is-scrollable");
    overlayScrollbarThumb.style.height = thumbHeight + "px";
    overlayScrollbarThumb.style.transform = "translateY(" + thumbTop + "px)";
  }

  function revealOverlayScrollbar() {
    syncOverlayScrollbar();
    if (!overlayScrollbar || !overlayScrollbar.classList.contains("is-scrollable")) return;
    clearOverlayScrollbarBoundaryHoverTimer();
    clearOverlayScrollbarHideTimer();
    overlayScrollbar.classList.add("is-visible");
  }

  function deferOverlayScrollbarHide(delay) {
    if (!overlayScrollbar || overlayScrollbarDragPointerId !== -1 ||
        !overlayScrollbar.classList.contains("is-scrollable") ||
        isOverlayScrollbarBoundaryHovered() || overlayScrollbarPointerHovered) return;
    clearOverlayScrollbarHideTimer();
    overlayScrollbarHideTimer = window.setTimeout(function () {
      overlayScrollbarHideTimer = 0;
      if (!isOverlayScrollbarInteractionActive()) {
        overlayScrollbar.classList.remove("is-visible");
      }
    }, Math.max(0, delay || 1000));
  }

  function scheduleOverlayScrollbarReveal() {
    if (!overlayScrollbar || overlayScrollbarDragPointerId !== -1) return;
    syncOverlayScrollbar();
    if (!overlayScrollbar.classList.contains("is-scrollable")) return;
    clearOverlayScrollbarHideTimer();
    if (overlayScrollbar.classList.contains("is-visible") ||
        overlayScrollbarBoundaryHoverTimer) return;
    overlayScrollbarBoundaryHoverTimer = window.setTimeout(function () {
      overlayScrollbarBoundaryHoverTimer = 0;
      if (isOverlayScrollbarBoundaryHovered() &&
          overlayScrollbarDragPointerId === -1) {
        revealOverlayScrollbar();
      }
    }, kOverlayScrollbarBoundaryRevealDelay);
  }

  function setOverlayScrollbarBoundaryHover(source, hovered) {
    if (source === "native") {
      overlayScrollbarNativeBoundaryHovered = !!hovered;
    } else {
      overlayScrollbarPreviewBoundaryHovered = !!hovered;
    }
    if (hovered) {
      scheduleOverlayScrollbarReveal();
      return;
    }
    if (!isOverlayScrollbarBoundaryHovered()) {
      clearOverlayScrollbarBoundaryHoverTimer();
      deferOverlayScrollbarHide(kOverlayScrollbarHideDelay);
    }
  }

  function setPreviewScrollFromOverlayPointer(clientY, thumbOffset) {
    if (!preview || !overlayScrollbar || !overlayScrollbarThumb) return;
    var trackRect = overlayScrollbar.getBoundingClientRect();
    var thumbRect = overlayScrollbarThumb.getBoundingClientRect();
    var maxScrollTop = Math.max(0, preview.scrollHeight - preview.clientHeight);
    var maxThumbTop = Math.max(0, trackRect.height - thumbRect.height);
    if (maxScrollTop <= 0 || maxThumbTop <= 0) return;
    var thumbTop = clientY - trackRect.top - thumbOffset;
    thumbTop = Math.max(0, Math.min(maxThumbTop, thumbTop));
    preview.scrollTop = Math.round(thumbTop / maxThumbTop * maxScrollTop);
  }

  function releaseOverlayScrollbarPointerCapture(pointerId) {
    if (pointerId === -1) return;
    try {
      if (overlayScrollbar && overlayScrollbar.releasePointerCapture &&
          overlayScrollbar.hasPointerCapture && overlayScrollbar.hasPointerCapture(pointerId)) {
        overlayScrollbar.releasePointerCapture(pointerId);
      }
    } catch (_) {
      // The pointer may already have been cancelled or captured elsewhere.
    }
  }

  function cancelOverlayScrollbarDrag() {
    var pointerId = overlayScrollbarDragPointerId;
    if (pointerId === -1) return;
    releaseOverlayScrollbarPointerCapture(pointerId);
    overlayScrollbarDragPointerId = -1;
    overlayScrollbarDragOffset = 0;
  }

  function beginOverlayScrollbarDrag(event) {
    if (!overlayScrollbar || !overlayScrollbarThumb || event.button !== 0 ||
        !overlayScrollbar.classList.contains("is-scrollable")) return;
    overlayScrollbarPointerHovered = true;
    clearOverlayScrollbarBoundaryHoverTimer();
    clearOverlayScrollbarHideTimer();
    var thumbRect = overlayScrollbarThumb.getBoundingClientRect();
    var pressedThumb = event.target === overlayScrollbarThumb;
    overlayScrollbarDragPointerId = event.pointerId;
    overlayScrollbarDragOffset = pressedThumb
      ? event.clientY - thumbRect.top
      : thumbRect.height / 2;
    try {
      if (overlayScrollbar.setPointerCapture) {
        overlayScrollbar.setPointerCapture(event.pointerId);
      }
    } catch (_) {
      // Pointer capture is best-effort; the active pointer still receives
      // normal events in WebView2 when capture is unavailable.
    }
    event.preventDefault();
    event.stopPropagation();
    revealOverlayScrollbar();
    setPreviewScrollFromOverlayPointer(event.clientY, overlayScrollbarDragOffset);
  }

  function moveOverlayScrollbarDrag(event) {
    if (event.pointerId !== overlayScrollbarDragPointerId) return;
    event.preventDefault();
    setPreviewScrollFromOverlayPointer(event.clientY, overlayScrollbarDragOffset);
    revealOverlayScrollbar();
  }

  function endOverlayScrollbarDrag(event) {
    if (event.pointerId !== overlayScrollbarDragPointerId) return;
    releaseOverlayScrollbarPointerCapture(event.pointerId);
    overlayScrollbarDragPointerId = -1;
    overlayScrollbarDragOffset = 0;
    deferOverlayScrollbarHide(kOverlayScrollbarHideDelay);
  }

  function resetOverlayScrollbarForRender() {
    clearOverlayScrollbarHideTimer();
    clearOverlayScrollbarBoundaryHoverTimer();
    overlayScrollbarPointerHovered = false;
    cancelOverlayScrollbarDrag();
    if (overlayScrollbar) overlayScrollbar.classList.remove("is-visible");
  }

  function scheduleContentMetrics() {
    if (metricsFrame) return;
    // WebView2 may pause requestAnimationFrame while its controller is hidden.
    // A timer lets native keep old content hidden until this render is measured.
    metricsFrame = window.setTimeout(function () {
      metricsFrame = 0;
      if (!preview || !preview.isConnected) return;
      var pixelRatio = Number(window.devicePixelRatio) || 1;
      // A scroll container reports at least its current client height. Measure
      // with a zero-height viewport so short documents report their intrinsic
      // Markdown height instead of feeding the current window size back into
      // the native auto-layout loop.
      var previousInlineHeight = preview.style.height;
      preview.style.height = "0px";
      var intrinsicScrollHeight = preview.scrollHeight;
      preview.style.height = previousInlineHeight;
      syncOverlayScrollbar();
      if (isOverlayScrollbarBoundaryHovered()) {
        scheduleOverlayScrollbarReveal();
      }
      if (!currentRenderToken) return;
      var scrollHeight = Math.ceil(intrinsicScrollHeight * pixelRatio);
      var scrollWidth = Math.ceil(preview.scrollWidth * pixelRatio);
      var clientWidth = Math.ceil(preview.clientWidth * pixelRatio);
      if (scrollHeight <= 0 || scrollWidth <= 0 || clientWidth <= 0) return;
      var key = currentRenderToken + ":" + scrollHeight + ":" +
        scrollWidth + ":" + clientWidth;
      if (key === lastMetricsKey) return;
      lastMetricsKey = key;
      postMessage({
        type: "previewContentMetrics",
        recordId: currentRecordId,
        renderToken: currentRenderToken,
        scrollHeight: scrollHeight,
        scrollWidth: scrollWidth,
        clientWidth: clientWidth
      });
    }, 0);
  }

  if (window.MutationObserver) {
    new MutationObserver(scheduleContentMetrics).observe(preview, {
      childList: true,
      subtree: true,
      characterData: true
    });
  }
  if (window.ResizeObserver) {
    new ResizeObserver(scheduleContentMetrics).observe(preview);
  }

  function setEmpty(state) {
    previewState = state || "unselected";
    preview.className = "markdown-body empty";
    preview.innerHTML = "";
    var div = document.createElement("div");
    div.className = "empty-state";
    div.textContent = previewState === "empty"
      ? t("This OCR record is empty.", "此 OCR 记录为空。")
      : t("No OCR record selected.", "未选择 OCR 记录。");
    preview.appendChild(div);
    resetCopyBadge();
    scheduleContentMetrics();
  }

  function setError(text) {
    previewState = "error";
    lastErrorText = text || "";
    preview.className = "markdown-body";
    preview.innerHTML = "";
    var div = document.createElement("div");
    div.className = "error-state";
    div.textContent = text || t("Failed to render Markdown.", "\u6E32\u67D3 Markdown \u5931\u8D25\u3002");
    preview.appendChild(div);
    resetCopyBadge();
    scheduleContentMetrics();
  }

  var security = window.ZenCropPreviewSecurity;
  if (!security) {
    throw new Error("Preview security asset is unavailable.");
  }
  var markdownAsset = window.ZenCropPreviewMarkdown;
  if (!markdownAsset || typeof markdownAsset.createRenderer !== "function") {
    throw new Error("Preview Markdown asset is unavailable.");
  }
  function createMarkdownRenderer() {
    return markdownAsset.createRenderer({
      security: security,
      markdownIt: window.markdownit,
      katex: window.katex,
      mermaid: window.mermaid,
      Chart: window.Chart,
      isCurrentGeneration: function (generation) { return generation === renderGeneration; }
    });
  }

  var markdownRenderer = createMarkdownRenderer();
  var blocksAsset = window.ZenCropPreviewBlocks;
  if (!blocksAsset || typeof blocksAsset.createBlockMapper !== "function") {
    throw new Error("Preview block mapping asset is unavailable.");
  }
  var blockMapper = blocksAsset.createBlockMapper({
    root: preview,
    markdown: markdownRenderer
  });
  var editorMarkdown = window.ZenCropPreviewEditorMarkdown;
  if (!editorMarkdown || typeof editorMarkdown.serialize !== "function" ||
      typeof editorMarkdown.canSerialize !== "function" ||
      typeof editorMarkdown.destination !== "function") {
    throw new Error("Preview editor Markdown asset is unavailable.");
  }
  var editorTable = window.ZenCropPreviewEditorTable;
  if (!editorTable || typeof editorTable.insertRow !== "function" ||
      typeof editorTable.deleteRow !== "function" ||
      typeof editorTable.insertColumn !== "function" ||
      typeof editorTable.deleteColumn !== "function" ||
      typeof editorTable.rangeCells !== "function") {
    throw new Error("Preview editor table asset is unavailable.");
  }
  var richEditorAsset = window.ZenCropPreviewRichEditor;
  if (!richEditorAsset || typeof richEditorAsset.createEditor !== "function") {
    throw new Error("Preview rich editor asset is unavailable.");
  }

  function createRichEditor(options) {
    var editorRenderer = createMarkdownRenderer();
    options.renderInto = function (body, markdown) {
      editorRenderer.renderInto(body, markdown, renderGeneration);
    };
    options.serialize = editorMarkdown.serialize;
    options.canSerialize = editorMarkdown.canSerialize;
    options.sanitizeHtml = security.sanitizeHtml;
    options.isSafeLinkHref = security.isSafeLinkHref;
    var editor = richEditorAsset.createEditor(options);
    var cleanup = editor.cleanup;
    editor.cleanup = function () {
      cleanup();
      editorRenderer.destroy();
    };
    return editor;
  }
  var transactionAsset = window.ZenCropPreviewEditTransaction;
  if (!transactionAsset || typeof transactionAsset.createTransaction !== "function") {
    throw new Error("Preview edit transaction asset is unavailable.");
  }
  var editTransaction = transactionAsset.createTransaction({
    postMessage: postMessage,
    sourceContext: function () {
      return {
        renderToken: currentRenderToken,
        canonicalSource: currentCanonicalSource,
        offsetUnit: currentOffsetUnit,
        revisionSha256: currentRevisionSha256
      };
    },
    onClosed: function () { applyBlockState(); },
    onPendingChanged: setActiveEditorPending
  });
  var formulaAsset = window.ZenCropPreviewFormulaEditor;
  if (!formulaAsset || typeof formulaAsset.createFormulaEditor !== "function") {
    throw new Error("Preview formula editor asset is unavailable.");
  }
  var buildFormulaEditor = formulaAsset.createFormulaEditor({
    katex: window.katex,
    createStatus: editorStatus,
    setStatus: setEditorStatus,
    addActions: function (toolbar, block, readContent, canSave, validate) {
      return appendEditorActions(toolbar, editTransaction.activeId(), block, readContent, canSave, validate);
    }
  });

  preview.addEventListener("click", function (event) {
    var node = event.target;
    while (node && node !== preview && node.nodeName !== "A") node = node.parentNode;
    if (!node || node === preview) return;
    event.preventDefault();
    var href = node.getAttribute("href") || "";
    var url = security.resolveUrl(href);
    if (url && security.isSafeLinkHref(href)) {
      postMessage({ type: "openExternal", url: url.href });
    }
  });

  preview.addEventListener("dblclick", function (event) {
    if (isActionOrEditorTarget(event.target)) return;
    if (event.target && event.target.closest &&
        event.target.closest(".ocr-preview-linked-block")) return;
    event.preventDefault();
    postMessage({
      type: "previewDocumentEdit",
      sourceRequired: transientRenderActive || !editorMarkdown.canSerialize(preview)
    });
  });

  function acceleratorVirtualKey(event) {
    if (!event.ctrlKey || event.altKey || event.metaKey) return 0;
    switch (event.key) {
      case "ArrowUp": return 0x26;
      case "ArrowDown": return 0x28;
      case "Home": return 0x24;
      case "End": return 0x23;
      case "f":
      case "F": return 0x46;
      case "0": return 0x30;
      case "-":
      case "_": return 0xBD;
      case "=":
      case "+": return 0xBB;
      default: return 0;
    }
  }

  window.addEventListener("wheel", function (event) {
    if (!event.ctrlKey || event.altKey || event.metaKey || !event.deltaY) return;
    event.preventDefault();
    postMessage({ type: "previewZoomStep", step: event.deltaY < 0 ? 1 : -1 });
  }, { passive: false });

  window.addEventListener("keydown", function (event) {
    if (event.key === "Escape" && !editTransaction.activeId() && (selectedBlockId || hoveredBlockId)) {
      event.preventDefault();
      event.stopPropagation();
      clearToolbarHideTimer();
      toolbarHovering = false;
      setPreviewHover("");
      setPreviewSelection("", false);
      hideFloatingToolbar();
      postMessage({ type: "previewBlockHover", id: "" });
      postMessage({ type: "previewBlockSelect", id: "" });
      return;
    }
    var virtualKey = acceleratorVirtualKey(event);
    if (!virtualKey) return;
    event.preventDefault();
    postMessage({ type: "acceleratorKey", virtualKey: virtualKey, ctrlKey: true });
  });

  function findBlockById(id) {
    for (var i = 0; i < currentBlocks.length; i++) {
      if (currentBlocks[i].id === id) return currentBlocks[i];
    }
    return null;
  }

  function blockElementHasId(element, id) {
    if (!element || !id) return false;
    if (!element._ocrPreviewBlockIds) {
      var ids = [(element.getAttribute("data-block-id") || "")].concat(
        (element.getAttribute("data-linked-block-ids") || "").split("\n"));
      element._ocrPreviewBlockIds = new Set(ids.filter(function (value) { return !!value; }));
    }
    return element._ocrPreviewBlockIds.has(id);
  }

  function findBlockElements(id) {
    if (!id) return [];
    var nodes = preview.querySelectorAll(".ocr-preview-linked-block[data-block-id]");
    var matches = [];
    for (var i = 0; i < nodes.length; i++) {
      if (nodes[i].classList.contains("ocr-preview-inline-editor")) continue;
      if (blockElementHasId(nodes[i], id)) matches.push(nodes[i]);
    }
    return matches;
  }

  function findBlockElement(id) {
    var nodes = findBlockElements(id);
    return nodes.length ? nodes[0] : null;
  }

  function isActionOrEditorTarget(target) {
    return !!(target && target.closest && (
      target.closest(".ocr-preview-editor") ||
      target.closest("a")
    ));
  }

  function applyBlockState(options) {
    options = options || {};
    var nodes = Array.prototype.slice.call(preview.querySelectorAll(".ocr-preview-linked-block[data-block-id]"));
    nodes.forEach(function (node) {
      var hovered = blockElementHasId(node, hoveredBlockId);
      var selected = blockElementHasId(node, selectedBlockId);
      var editing = blockElementHasId(node, editTransaction.activeId());
      node.classList.toggle("is-hovered", hovered);
      node.classList.toggle("is-selected", selected);
      node.classList.toggle("is-editing", editing);
    });

    if (options.ensureVisible && selectedBlockId) {
      var selectedNode = findBlockElement(selectedBlockId);
      if (selectedNode && typeof selectedNode.scrollIntoView === "function") {
        selectedNode.scrollIntoView({ block: "nearest", inline: "nearest" });
      }
    }
    syncFloatingToolbar();
  }

  function setPreviewHover(id) {
    hoveredBlockId = String(id || "");
    applyBlockState();
  }

  function setPreviewSelection(id, ensureVisible) {
    selectedBlockId = String(id || "");
    applyBlockState({ ensureVisible: !!ensureVisible });
  }

  function clearToolbarHideTimer() {
    if (toolbarHideTimer) {
      window.clearTimeout(toolbarHideTimer);
      toolbarHideTimer = 0;
    }
  }

  function clipboardWriteText(text, done) {
    text = String(text || "");
    function finish(copied) {
      if (done) done(copied);
    }
    if (navigator.clipboard && navigator.clipboard.writeText) {
      navigator.clipboard.writeText(text).then(function () {
        finish(true);
      }, function () {
        finish(false);
      });
      return;
    }
    var textarea = document.createElement("textarea");
    textarea.value = text;
    textarea.setAttribute("readonly", "readonly");
    textarea.style.position = "fixed";
    textarea.style.left = "-9999px";
    document.body.appendChild(textarea);
    var copied = false;
    try {
      textarea.select();
      copied = document.execCommand("copy") === true;
    } catch (_) {
      // Clipboard may be unavailable in locked-down WebView profiles.
    }
    document.body.removeChild(textarea);
    finish(copied);
  }

  function blockSupportsInlineEditing(block) {
    if (!block || block.editable === false) return false;
    var kind = blockMapper.kindOf(block);
    return kind === "text" || kind === "heading" || kind === "formula" || kind === "table" || kind === "image";
  }

  function applyFloatingToolbarLanguage() {
    if (!floatingToolbar) return;
    floatingToolbar.setAttribute("aria-label", t("Preview block tools", "预览块工具"));
    if (toolbarCopyButton) {
      toolbarCopyButton.textContent = t("Copy", "复制");
      toolbarCopyButton.title = t("Copy block content", "复制块内容");
    }
    if (toolbarEditButton) {
      toolbarEditButton.textContent = t("Edit", "编辑");
      toolbarEditButton.title = t("Edit block", "编辑块");
    }
  }

  function ensureFloatingToolbar() {
    if (floatingToolbar) return floatingToolbar;
    var toolbar = document.createElement("div");
    toolbar.className = "ocr-preview-floating-toolbar";
    toolbar.setAttribute("role", "toolbar");
    toolbar.setAttribute("aria-label", t("Preview block tools", "预览块工具"));

    var copyButton = document.createElement("button");
    copyButton.type = "button";
    copyButton.className = "ocr-preview-tool-button";
    copyButton.textContent = t("Copy", "复制");
    copyButton.title = t("Copy block content", "复制块内容");
    copyButton.addEventListener("click", function (event) {
      event.preventDefault();
      event.stopPropagation();
      var block = findBlockById(toolbarBlockId);
      var element = findBlockElement(toolbarBlockId);
      clipboardWriteText(block && block.content ? block.content : (element ? element.innerText : ""));
    });

    var editButton = document.createElement("button");
    editButton.type = "button";
    editButton.className = "ocr-preview-tool-button is-primary";
    editButton.textContent = t("Edit", "编辑");
    editButton.title = t("Edit block", "编辑块");
    editButton.addEventListener("click", function (event) {
      event.preventDefault();
      event.stopPropagation();
      requestPreviewEdit(toolbarBlockId);
    });

    toolbarCopyButton = copyButton;
    toolbarEditButton = editButton;
    toolbar.appendChild(copyButton);
    toolbar.appendChild(editButton);
    toolbar.addEventListener("mouseenter", function () {
      toolbarHovering = true;
      clearToolbarHideTimer();
      if (toolbarBlockId) {
        setPreviewHover(toolbarBlockId);
        postMessage({ type: "previewBlockHover", id: toolbarBlockId });
      }
    });
    toolbar.addEventListener("mouseleave", function () {
      toolbarHovering = false;
      if (!selectedBlockId || selectedBlockId !== toolbarBlockId) {
        setPreviewHover("");
        postMessage({ type: "previewBlockHover", id: "" });
      }
      syncFloatingToolbar();
    });
    preview.appendChild(toolbar);
    floatingToolbar = toolbar;
    return toolbar;
  }

  function positionFloatingToolbar(toolbar, element) {
    if (!toolbar || !element) return;
    toolbar.style.display = "flex";
    var previewRect = preview.getBoundingClientRect();
    var elementRect = element.getBoundingClientRect();
    var width = toolbar.offsetWidth || 96;
    var height = toolbar.offsetHeight || 32;
    var left = elementRect.right - previewRect.left + preview.scrollLeft - width;
    var top = elementRect.top - previewRect.top + preview.scrollTop - height - 6;
    var minLeft = preview.scrollLeft + 6;
    var maxLeft = preview.scrollLeft + preview.clientWidth - width - 6;
    var minTop = preview.scrollTop + 6;
    var maxTop = preview.scrollTop + preview.clientHeight - height - 6;
    if (top < minTop) top = elementRect.top - previewRect.top + preview.scrollTop + 6;
    if (maxLeft >= minLeft) left = Math.max(minLeft, Math.min(left, maxLeft));
    if (maxTop >= minTop) top = Math.max(minTop, Math.min(top, maxTop));
    toolbar.style.left = Math.max(0, left) + "px";
    toolbar.style.top = Math.max(0, top) + "px";
  }

  function hideFloatingToolbar() {
    if (!floatingToolbar) return;
    floatingToolbar.style.display = "none";
    toolbarBlockId = "";
  }

  function syncFloatingToolbar() {
    if (editTransaction.activeId()) {
      hideFloatingToolbar();
      return;
    }
    var requestedId = hoveredBlockId || selectedBlockId;
    var element = findBlockElement(requestedId);
    var primaryId = element ? (element.getAttribute("data-block-id") || requestedId) : requestedId;
    var block = findBlockById(primaryId);
    if (!requestedId || !element || !block) {
      if (!toolbarHovering) hideFloatingToolbar();
      return;
    }
    var toolbar = ensureFloatingToolbar();
    toolbarBlockId = primaryId;
    var editButton = toolbar.querySelector(".ocr-preview-tool-button.is-primary");
    if (editButton) editButton.style.display = blockSupportsInlineEditing(block) ? "" : "none";
    positionFloatingToolbar(toolbar, element);
  }

  function scheduleHoverClear(blockId) {
    clearToolbarHideTimer();
    toolbarHideTimer = window.setTimeout(function () {
      toolbarHideTimer = 0;
      if (toolbarHovering) return;
      if (hoveredBlockId === blockId) {
        setPreviewHover("");
        postMessage({ type: "previewBlockHover", id: "" });
      }
      syncFloatingToolbar();
    }, 90);
  }

  function editorButton(text, title, onClick) {
    var button = document.createElement("button");
    button.type = "button";
    button.className = "ocr-preview-editor-button";
    button.textContent = text;
    button.title = title || text;
    button.addEventListener("mousedown", function (event) {
      event.preventDefault();
    });
    button.addEventListener("click", onClick);
    return button;
  }

  function finishInlineEditor(restoreOriginal) {
    editTransaction.close(restoreOriginal);
    pendingDocumentSave = null;
    clearActiveEditorState();
    scheduleCopyBadgeSync();
  }

  function editorStatus() {
    var status = document.createElement("div");
    status.className = "ocr-preview-editor-status";
    status.setAttribute("role", "status");
    status.setAttribute("aria-live", "polite");
    return status;
  }

  function setEditorStatus(status, message, isError) {
    if (!status) return;
    status.textContent = message || "";
    status.classList.toggle("is-error", !!isError);
  }

  function commitPreviewBlockSave(id, block, content) {
    return editTransaction.requestSave(id, block, content);
  }

  function commitPreviewBlockRestore(id, block) {
    return editTransaction.requestRestore(id, block);
  }

  function appendEditorActions(toolbar, id, block, readContent, canSave, validateBeforeSave) {
    var restore = null;
    if (block.edited) {
      restore = editorButton("Restore OCR",
        block.canRestoreOriginal
          ? "Restore the original OCR result"
          : "Original OCR was not retained for this older edit; run OCR again",
        function () {
        if (!restore.disabled) commitPreviewBlockRestore(id, block);
      });
      restore.classList.add("is-restore");
      toolbar.appendChild(restore);
    }
    var spacer = document.createElement("span");
    spacer.className = "ocr-preview-editor-spacer";
    toolbar.appendChild(spacer);

    var cancel = editorButton("Cancel", "Cancel (Esc)", function () {
      postMessage({ type: "previewBlockCancel", id: id, renderToken: currentRenderToken });
      finishInlineEditor(true);
    });
    toolbar.appendChild(cancel);

    var save = editorButton("Save", "Save (Ctrl+S)", function () {
      if (save.disabled) return;
      if (validateBeforeSave && !validateBeforeSave()) {
        refresh();
        return;
      }
      commitPreviewBlockSave(id, block, readContent());
    });
    save.classList.add("is-primary");
    toolbar.appendChild(save);

    function refresh() {
      var pending = editTransaction.hasPending();
      save.disabled = pending || (canSave ? !canSave() : false);
      if (restore) restore.disabled = pending || !block.canRestoreOriginal;
    }
    refresh();
    var control = {
      save: function () {
        refresh();
        if (save.disabled) return;
        if (validateBeforeSave && !validateBeforeSave()) {
          refresh();
          return;
        }
        commitPreviewBlockSave(id, block, readContent());
      },
      refresh: refresh,
    };
    return control;
  }

  function buildTextEditor(bodyHost, block, element) {
    var originalSource = block.visibleSourceContent || block.content || element.innerText || "";
    var editor = createRichEditor({
      bodyHost: bodyHost,
      source: originalSource,
      onStateChanged: function (state) {
        setActiveEditorState("block", editTransaction.activeId(), state.dirty,
          state.composing, state.canSave, editTransaction.hasPending());
      }
    });
    var id = editTransaction.activeId();
    var saveControl = {
      save: function () {
        editor.refreshActions();
        if (editTransaction.hasPending() || !editor.canSave()) return;
        commitPreviewBlockSave(id, block, editor.readContent());
      },
      refresh: function () { editor.refreshActions(); }
    };
    editor.setActions({
      save: saveControl.save,
      cancel: function () {
        postMessage({ type: "previewBlockCancel", id: id, renderToken: currentRenderToken });
        finishInlineEditor(true);
      },
      restore: function () {
        if (!editTransaction.hasPending() && block.canRestoreOriginal) commitPreviewBlockRestore(id, block);
      },
      canRestore: !!(block.edited && block.canRestoreOriginal),
      isPending: function () { return editTransaction.hasPending(); }
    });
    editor.saveControl = saveControl;
    setActiveEditorState("block", editTransaction.activeId(), false, false, true, false);
    return editor;
  }

  function splitMarkdownTableRow(line) {
    var text = String(line || "").trim();
    if (text.charAt(0) === "|") text = text.slice(1);
    if (text.charAt(text.length - 1) === "|") text = text.slice(0, -1);
    var cells = [];
    var cell = "";
    var escaped = false;
    for (var i = 0; i < text.length; i++) {
      var ch = text.charAt(i);
      if (escaped) {
        cell += ch;
        escaped = false;
      } else if (ch === "\\") {
        cell += ch;
        escaped = true;
      } else if (ch === "|") {
        cells.push(cell.trim());
        cell = "";
      } else {
        cell += ch;
      }
    }
    cells.push(cell.trim());
    return cells;
  }

  function isMarkdownTableSeparator(line) {
    var cells = splitMarkdownTableRow(line);
    return cells.length > 0 && cells.every(function (cell) {
      return /^:?-+:?$/.test(cell.replace(/\s+/g, ""));
    });
  }

  function markdownTableAlignments(line) {
    return splitMarkdownTableRow(line).map(function (cell) {
      var compact = cell.replace(/\s+/g, "");
      if (compact.charAt(0) === ":" && compact.charAt(compact.length - 1) === ":") return "center";
      if (compact.charAt(compact.length - 1) === ":") return "right";
      if (compact.charAt(0) === ":") return "left";
      return "none";
    });
  }

  function findMarkdownTableSegment(content) {
    var normalized = String(content || "").replace(/\r\n?/g, "\n");
    var lines = normalized.split("\n");
    for (var i = 0; i + 1 < lines.length; i++) {
      if (lines[i].indexOf("|") === -1 || !isMarkdownTableSeparator(lines[i + 1])) continue;
      var end = i + 2;
      while (end < lines.length && lines[end].trim() && lines[end].indexOf("|") !== -1) end++;
      var rows = [splitMarkdownTableRow(lines[i])];
      for (var rowIndex = i + 2; rowIndex < end; rowIndex++) {
        rows.push(splitMarkdownTableRow(lines[rowIndex]));
      }
      return {
        format: "markdown",
        prefix: lines.slice(0, i).join("\n"),
        suffix: lines.slice(end).join("\n"),
        rows: rows,
        alignments: markdownTableAlignments(lines[i + 1])
      };
    }
    return null;
  }

  function findHtmlTableSegment(content) {
    var text = String(content || "");
    var match = /<table\b[\s\S]*?<\/table\s*>/i.exec(text);
    if (!match) return null;
    var container = document.createElement("div");
    container.innerHTML = security.sanitizeHtml(match[0]);
    var table = container.querySelector("table");
    if (!table) return null;
    return {
      format: "html",
      prefix: text.slice(0, match.index),
      suffix: text.slice(match.index + match[0].length),
      table: table
    };
  }

  function buildMarkdownGridTable(rows) {
    var table = document.createElement("table");
    var thead = document.createElement("thead");
    var tbody = document.createElement("tbody");
    table.appendChild(thead);
    table.appendChild(tbody);
    var columnCount = (rows || []).reduce(function (maximum, row) {
      return Math.max(maximum, (row || []).length);
    }, 1);
    (rows || []).forEach(function (row, rowIndex) {
      var tr = document.createElement("tr");
      var parent = rowIndex === 0 ? thead : tbody;
      for (var columnIndex = 0; columnIndex < columnCount; columnIndex++) {
        var value = (row || [])[columnIndex] || "";
        var cell = document.createElement(rowIndex === 0 ? "th" : "td");
        markdownRenderer.renderInto(cell, value, renderGeneration);
        tr.appendChild(cell);
      }
      parent.appendChild(tr);
    });
    if (!table.rows.length) {
      var emptyRow = document.createElement("tr");
      var emptyCell = document.createElement("th");
      emptyCell.textContent = "";
      emptyRow.appendChild(emptyCell);
      thead.appendChild(emptyRow);
    }
    return table;
  }

  function parseTableEditorState(content) {
    var markdown = findMarkdownTableSegment(content);
    if (markdown) {
      markdown.table = buildMarkdownGridTable(markdown.rows);
      return markdown;
    }
    var html = findHtmlTableSegment(content);
    if (html) return html;
    var fallback = document.createElement("div");
    markdownRenderer.renderInto(fallback, content || "", renderGeneration);
    var table = fallback.querySelector("table");
    if (!table) return null;
    return { format: "html", prefix: "", suffix: "", table: table };
  }

  function tableHasSpans(table) {
    return Array.prototype.slice.call(table.querySelectorAll("th,td")).some(function (cell) {
      return Number(cell.rowSpan || 1) > 1 || Number(cell.colSpan || 1) > 1;
    });
  }

  function tableMatrix(table) {
    var matrix = [];
    var entries = [];
    Array.prototype.slice.call(table.rows || []).forEach(function (row, rowIndex) {
      if (!matrix[rowIndex]) matrix[rowIndex] = [];
      var columnIndex = 0;
      Array.prototype.slice.call(row.cells || []).forEach(function (cell) {
        while (matrix[rowIndex][columnIndex]) columnIndex++;
        var rowSpan = Math.max(1, Number(cell.rowSpan || 1));
        var colSpan = Math.max(1, Number(cell.colSpan || 1));
        var entry = { cell: cell, row: rowIndex, column: columnIndex, rowSpan: rowSpan, colSpan: colSpan };
        entries.push(entry);
        for (var r = rowIndex; r < rowIndex + rowSpan; r++) {
          if (!matrix[r]) matrix[r] = [];
          for (var c = columnIndex; c < columnIndex + colSpan; c++) matrix[r][c] = entry;
        }
        columnIndex += colSpan;
      });
    });
    return { matrix: matrix, entries: entries };
  }

  function stripEditorTableAttributes(table) {
    var clone = table.cloneNode(true);
    Array.prototype.slice.call(clone.querySelectorAll("th,td")).forEach(function (cell) {
      cell.removeAttribute("contenteditable");
      cell.removeAttribute("tabindex");
      cell.classList.remove("is-active", "is-range-selected");
      if (!cell.className) cell.removeAttribute("class");
    });
    return clone;
  }

  function serializeTableAsHtml(table) {
    return security.sanitizeHtml(stripEditorTableAttributes(table).outerHTML).trim();
  }

  function serializeTableAsMarkdown(table, alignments) {
    if (tableHasSpans(table)) return serializeTableAsHtml(table);
    var rows = Array.prototype.slice.call(table.rows || []);
    if (!rows.length) return "";
    var columns = rows.reduce(function (maximum, row) {
      return Math.max(maximum, row.cells.length);
    }, 1);
    var serialized = rows.map(function (row) {
      var cells = [];
      for (var column = 0; column < columns; column++) {
        var cell = row.cells[column];
        cells.push(cell
          ? editorMarkdown.serialize(cell).replace(/\s+$/g, "").replace(/\|/g, "\\|").replace(/\n+/g, "<br>").trim()
          : "");
      }
      return "| " + cells.join(" | ") + " |";
    });
    var separators = [];
    for (var i = 0; i < columns; i++) {
      var alignment = alignments && alignments[i];
      separators.push(alignment === "left" ? ":---" :
        (alignment === "center" ? ":---:" : (alignment === "right" ? "---:" : "---")));
    }
    serialized.splice(1, 0, "| " + separators.join(" | ") + " |");
    return serialized.join("\n");
  }

  function joinEditorDocumentParts(prefix, core, suffix) {
    var out = "";
    if (prefix) out += prefix.replace(/\s+$/g, "");
    if (out && core) out += "\n\n";
    out += core;
    if (suffix) {
      if (out) out += "\n\n";
      out += suffix.replace(/^\s+/g, "");
    }
    return out.trim();
  }

  function buildTableEditor(toolbar, bodyHost, block, element) {
    var original = block.visibleSourceContent || block.content || element.innerText || "";
    var state = parseTableEditorState(original);
    var valid = !!state;
    var forceHtml = state && state.format === "html";
    var activeCell = null;
    var anchorCell = null;
    var selectedCells = [];
    var sourceMode = false;
    var previewTimer = 0;
    var saveControl = null;
    var dirty = false;

    var modeBar = document.createElement("div");
    modeBar.className = "ocr-preview-editor-tabs";
    var gridTab = editorButton("Grid", "Edit table cells", function () { switchMode(false); });
    var sourceTab = editorButton("Markdown", "Edit table source", function () { switchMode(true); });
    gridTab.classList.add("is-active");
    modeBar.appendChild(gridTab);
    modeBar.appendChild(sourceTab);

    var gridPanel = document.createElement("div");
    gridPanel.className = "ocr-preview-table-grid-panel";
    var gridTools = document.createElement("div");
    gridTools.className = "ocr-preview-table-grid-tools";
    var gridScroll = document.createElement("div");
    gridScroll.className = "ocr-preview-table-grid-scroll";
    var sourcePanel = document.createElement("div");
    sourcePanel.className = "ocr-preview-table-source-panel";
    sourcePanel.hidden = true;
    var source = document.createElement("textarea");
    source.className = "ocr-preview-editor-textarea ocr-preview-table-source";
    source.setAttribute("spellcheck", "false");
    source.setAttribute("aria-label", "Table Markdown or HTML source");
    var rendered = document.createElement("div");
    rendered.className = "ocr-preview-table-live-preview markdown-body";
    var status = editorStatus();
    sourcePanel.appendChild(source);
    sourcePanel.appendChild(rendered);

    function currentTable() {
      return gridScroll.querySelector("table");
    }

    function currentContent() {
      if (!dirty) return original;
      if (sourceMode) return source.value.trim();
      var table = currentTable();
      if (!table || !state) return "";
      var tableSource = (forceHtml || state.format === "html")
        ? serializeTableAsHtml(table)
        : serializeTableAsMarkdown(table, state.alignments);
      return joinEditorDocumentParts(state.prefix, tableSource, state.suffix);
    }

    function refreshCellState() {
      var table = currentTable();
      if (!table) return;
      Array.prototype.slice.call(table.querySelectorAll("th,td")).forEach(function (cell) {
        cell.classList.toggle("is-active", cell === activeCell);
        cell.classList.toggle("is-range-selected", selectedCells.indexOf(cell) !== -1);
      });
    }

    function setSelection(cells, active) {
      selectedCells = cells || [];
      activeCell = active || selectedCells[0] || null;
      if (activeCell && !anchorCell) anchorCell = activeCell;
      refreshCellState();
    }

    function prepareGridCells(table) {
      Array.prototype.slice.call(table.querySelectorAll("th,td")).forEach(function (cell) {
        cell.setAttribute("contenteditable", "true");
        cell.setAttribute("tabindex", "0");
      });
    }

    function prepareGridTable(table) {
      prepareGridCells(table);
      gridScroll.innerHTML = "";
      gridScroll.appendChild(table);
      var first = table.querySelector("th,td");
      anchorCell = first;
      setSelection(first ? [first] : [], first);
    }

    function selectRange(target) {
      var table = currentTable();
      if (!tableHasSpans(table)) {
        setSelection(editorTable.rangeCells(table, anchorCell, target), target);
        return;
      }
      var layout = tableMatrix(table);
      var from = layout.entries.filter(function (entry) { return entry.cell === anchorCell; })[0];
      var to = layout.entries.filter(function (entry) { return entry.cell === target; })[0];
      if (!from || !to) {
        anchorCell = target;
        setSelection([target], target);
        return;
      }
      var top = Math.min(from.row, to.row);
      var bottom = Math.max(from.row + from.rowSpan - 1, to.row + to.rowSpan - 1);
      var left = Math.min(from.column, to.column);
      var right = Math.max(from.column + from.colSpan - 1, to.column + to.colSpan - 1);
      var cells = layout.entries.filter(function (entry) {
        return entry.row <= bottom && entry.row + entry.rowSpan - 1 >= top &&
          entry.column <= right && entry.column + entry.colSpan - 1 >= left;
      }).map(function (entry) { return entry.cell; });
      setSelection(cells, target);
    }

    gridScroll.addEventListener("click", function (event) {
      var cell = event.target && event.target.closest ? event.target.closest("th,td") : null;
      if (!cell || !currentTable() || !currentTable().contains(cell)) return;
      if (event.shiftKey && anchorCell) selectRange(cell);
      else {
        anchorCell = cell;
        setSelection([cell], cell);
      }
    });
    gridScroll.addEventListener("focusin", function (event) {
      var cell = event.target && event.target.closest ? event.target.closest("th,td") : null;
      if (cell && currentTable() && currentTable().contains(cell)) {
        activeCell = cell;
        if (!selectedCells.length || selectedCells.indexOf(cell) === -1) {
          anchorCell = cell;
          selectedCells = [cell];
        }
        refreshCellState();
      }
    });

    function requireSimpleGrid() {
      if (!tableHasSpans(currentTable())) return true;
      setEditorStatus(status, "Split merged cells before changing rows or columns.", true);
      return false;
    }

    function addRow() {
      var table = currentTable();
      if (!table || !requireSimpleGrid()) return;
      var reference = activeCell || (table.rows.length
        ? table.rows[table.rows.length - 1].cells[0] : null);
      anchorCell = editorTable.insertRow(table, reference, true);
      prepareGridCells(table);
      setSelection(anchorCell ? [anchorCell] : [], anchorCell);
      scheduleTablePreview();
    }

    function deleteRow() {
      var table = currentTable();
      if (!table || !requireSimpleGrid()) return;
      anchorCell = editorTable.deleteRow(table, activeCell);
      if (!anchorCell) return;
      setSelection(anchorCell ? [anchorCell] : [], anchorCell);
      scheduleTablePreview();
    }

    function addColumn() {
      var table = currentTable();
      if (!table || !requireSimpleGrid()) return;
      var reference = activeCell || table.querySelector("th,td");
      if (!reference) return;
      var index = reference.cellIndex + 1;
      var selected = editorTable.insertColumn(table, reference, true);
      if (!selected) return;
      if (state && state.alignments) state.alignments.splice(index, 0, "none");
      prepareGridCells(table);
      anchorCell = selected;
      setSelection(selected ? [selected] : [], selected);
      scheduleTablePreview();
    }

    function deleteColumn() {
      var table = currentTable();
      if (!table || !requireSimpleGrid()) return;
      var reference = activeCell || table.querySelector("th,td");
      if (!reference) return;
      var index = reference.cellIndex;
      var selected = editorTable.deleteColumn(table, reference);
      if (!selected) return;
      if (state && state.alignments) state.alignments.splice(index, 1);
      anchorCell = selected;
      setSelection(anchorCell ? [anchorCell] : [], anchorCell);
      scheduleTablePreview();
    }

    function mergeCells() {
      var table = currentTable();
      if (!table || selectedCells.length < 2) return;
      var layout = tableMatrix(table);
      var entries = layout.entries.filter(function (entry) {
        return selectedCells.indexOf(entry.cell) !== -1;
      });
      var top = Math.min.apply(Math, entries.map(function (entry) { return entry.row; }));
      var left = Math.min.apply(Math, entries.map(function (entry) { return entry.column; }));
      var bottom = Math.max.apply(Math, entries.map(function (entry) { return entry.row + entry.rowSpan - 1; }));
      var right = Math.max.apply(Math, entries.map(function (entry) { return entry.column + entry.colSpan - 1; }));
      for (var r = top; r <= bottom; r++) {
        for (var c = left; c <= right; c++) {
          var covered = layout.matrix[r] && layout.matrix[r][c];
          if (!covered || selectedCells.indexOf(covered.cell) === -1) {
            setEditorStatus(status, "Select a complete rectangular cell range to merge.", true);
            return;
          }
        }
      }
      var topLeft = layout.matrix[top][left].cell;
      var content = entries.map(function (entry) {
        return entry.cell.innerHTML.trim();
      }).filter(Boolean);
      topLeft.innerHTML = content.join("<br>") || "<br>";
      topLeft.rowSpan = bottom - top + 1;
      topLeft.colSpan = right - left + 1;
      entries.forEach(function (entry) {
        if (entry.cell !== topLeft && entry.cell.parentNode) entry.cell.parentNode.removeChild(entry.cell);
      });
      forceHtml = true;
      anchorCell = topLeft;
      setSelection([topLeft], topLeft);
      setEditorStatus(status, "Merged cells will be saved as an HTML table.", false);
      scheduleTablePreview();
    }

    function insertBlankCellAt(table, rowIndex, columnIndex, tagName) {
      var row = table.rows[rowIndex];
      if (!row) return null;
      var layout = tableMatrix(table);
      var before = null;
      layout.entries.some(function (entry) {
        if (entry.row === rowIndex && entry.column >= columnIndex) {
          before = entry.cell;
          return true;
        }
        return false;
      });
      var cell = document.createElement(tagName || "td");
      cell.setAttribute("contenteditable", "true");
      cell.setAttribute("tabindex", "0");
      cell.innerHTML = "<br>";
      row.insertBefore(cell, before);
      return cell;
    }

    function splitCell() {
      var table = currentTable();
      if (!table || !activeCell) return;
      var layout = tableMatrix(table);
      var entry = layout.entries.filter(function (item) { return item.cell === activeCell; })[0];
      if (!entry || (entry.rowSpan === 1 && entry.colSpan === 1)) return;
      var tag = activeCell.nodeName.toLowerCase();
      activeCell.rowSpan = 1;
      activeCell.colSpan = 1;
      for (var r = entry.row; r < entry.row + entry.rowSpan; r++) {
        for (var c = entry.column; c < entry.column + entry.colSpan; c++) {
          if (r === entry.row && c === entry.column) continue;
          insertBlankCellAt(table, r, c, tag);
        }
      }
      anchorCell = activeCell;
      setSelection([activeCell], activeCell);
      scheduleTablePreview();
    }

    function formatCell(command) {
      if (!activeCell) return;
      activeCell.focus();
      document.execCommand(command, false, null);
      scheduleTablePreview();
    }

    gridTools.appendChild(editorButton("+ Row", "Insert row", addRow));
    gridTools.appendChild(editorButton("- Row", "Delete row", deleteRow));
    gridTools.appendChild(editorButton("+ Col", "Insert column", addColumn));
    gridTools.appendChild(editorButton("- Col", "Delete column", deleteColumn));
    gridTools.appendChild(editorButton("Merge", "Merge selected cells", mergeCells));
    gridTools.appendChild(editorButton("Split", "Split active merged cell", splitCell));
    gridTools.appendChild(editorButton("B", "Bold cell text", function () { formatCell("bold"); }));
    gridTools.appendChild(editorButton("I", "Italic cell text", function () { formatCell("italic"); }));
    gridTools.appendChild(editorButton("S", "Strikethrough cell text", function () { formatCell("strikeThrough"); }));
    gridPanel.appendChild(gridTools);
    gridPanel.appendChild(gridScroll);

    function validateSource() {
      var parsed = parseTableEditorState(source.value);
      valid = !!parsed;
      if (valid) {
        markdownRenderer.renderInto(rendered, source.value, renderGeneration);
        setEditorStatus(status, "Table preview ready.", false);
      } else {
        rendered.innerHTML = "";
        setEditorStatus(status, "Source must contain a Markdown or HTML table.", true);
      }
      if (saveControl) saveControl.refresh();
    }

    function scheduleSourceValidation() {
      if (previewTimer) window.clearTimeout(previewTimer);
      dirty = true;
      valid = false;
      if (saveControl) saveControl.refresh();
      previewTimer = window.setTimeout(function () {
        previewTimer = 0;
        validateSource();
      }, 220);
    }

    function scheduleTablePreview() {
      if (previewTimer) window.clearTimeout(previewTimer);
      dirty = true;
      valid = !!currentTable();
      if (saveControl) saveControl.refresh();
      previewTimer = window.setTimeout(function () {
        previewTimer = 0;
        markdownRenderer.renderInto(rendered, currentContent(), renderGeneration);
        valid = !!currentTable();
        if (saveControl) saveControl.refresh();
      }, 120);
    }

    function validateCurrentTable() {
      if (previewTimer) {
        window.clearTimeout(previewTimer);
        previewTimer = 0;
      }
      if (sourceMode) {
        validateSource();
      } else {
        valid = !!currentTable() && !!parseTableEditorState(currentContent());
        if (saveControl) saveControl.refresh();
      }
      return valid;
    }

    function switchMode(toSource) {
      if (toSource === sourceMode) return;
      if (toSource) {
        source.value = currentContent();
        sourceMode = true;
        gridPanel.hidden = true;
        sourcePanel.hidden = false;
        gridTab.classList.remove("is-active");
        sourceTab.classList.add("is-active");
        validateSource();
        source.focus();
      } else {
        var parsed = parseTableEditorState(source.value);
        if (!parsed) {
          setEditorStatus(status, "Fix the table source before returning to Grid.", true);
          return;
        }
        state = parsed;
        forceHtml = state.format === "html";
        prepareGridTable(state.table.cloneNode(true));
        sourceMode = false;
        sourcePanel.hidden = true;
        gridPanel.hidden = false;
        sourceTab.classList.remove("is-active");
        gridTab.classList.add("is-active");
        valid = true;
        if (saveControl) saveControl.refresh();
        if (activeCell) activeCell.focus();
      }
    }

    source.addEventListener("input", scheduleSourceValidation);
    gridScroll.addEventListener("input", scheduleTablePreview);
    bodyHost.classList.add("ocr-preview-table-editor");
    bodyHost.appendChild(modeBar);
    bodyHost.appendChild(gridPanel);
    bodyHost.appendChild(sourcePanel);
    bodyHost.appendChild(status);

    if (state) {
      prepareGridTable(state.table.cloneNode(true));
      source.value = currentContent();
      markdownRenderer.renderInto(rendered, source.value, renderGeneration);
      setEditorStatus(status, "Shift-click cells to select a merge range.", false);
    } else {
      sourceMode = true;
      gridPanel.hidden = true;
      sourcePanel.hidden = false;
      gridTab.classList.remove("is-active");
      sourceTab.classList.add("is-active");
      source.value = original;
      setEditorStatus(status, "Source must contain a Markdown or HTML table.", true);
    }

    saveControl = appendEditorActions(
      toolbar,
      editTransaction.activeId(),
      block,
      currentContent,
      function () { return valid; },
      validateCurrentTable);
    return {
      saveControl: saveControl,
      cleanup: function () { if (previewTimer) window.clearTimeout(previewTimer); },
      focus: function () {
        if (sourceMode) source.focus();
        else if (activeCell) activeCell.focus();
      },
      readContent: currentContent,
      canSave: function () { return valid; },
      validateBeforeSave: validateCurrentTable
    };
  }

  function parseImageEditorState(content, element) {
    var raw = String(content || "");
    var renderedImage = null;
    if (element) {
      renderedImage = element.nodeName && element.nodeName.toLowerCase() === "img"
        ? element
        : (element.querySelector ? element.querySelector("img") : null);
    }
    var state = {
      format: /<img\b/i.test(raw) ? "html" : "markdown",
      source: "",
      alt: renderedImage ? (renderedImage.getAttribute("alt") || "") : "",
      title: renderedImage ? (renderedImage.getAttribute("title") || "") : "",
      target: "",
      caption: "",
      renderedSource: renderedImage ? (renderedImage.currentSrc || renderedImage.src || "") : ""
    };

    var markdownImageFound = false;
    if (state.format === "markdown") {
      try {
        markdownRenderer.parseSource(raw, {}).some(function (token) {
          if (!token.children) return false;
          var activeLink = "";
          return token.children.some(function (child) {
            if (child.type === "link_open") activeLink = child.attrGet("href") || "";
            if (child.type === "link_close") activeLink = "";
            if (child.type !== "image") return false;
            state.alt = child.content || "";
            state.source = child.attrGet("src") || "";
            state.title = child.attrGet("title") || "";
            state.target = activeLink;
            markdownImageFound = true;
            return true;
          });
        });
      } catch (_) {
        markdownImageFound = false;
      }
    }
    if (!markdownImageFound && state.format === "markdown") {
      var imageMatch = /!\[([^\]]*)\]\(\s*(?:<([^>\r\n]+)>|([^\s)\r\n]+))(?:\s+["']([^"'\r\n]*)["'])?\s*\)/.exec(raw);
      if (imageMatch) {
        state.alt = imageMatch[1] || "";
        state.source = imageMatch[2] || imageMatch[3] || "";
        state.title = imageMatch[4] || "";
      }
    } else if (state.format === "html") {
      var holder = document.createElement("div");
      holder.innerHTML = security.sanitizeHtml(raw);
      var img = holder.querySelector("img");
      if (img) {
        state.source = img.getAttribute("src") || "";
        state.alt = img.hasAttribute("alt") ? (img.getAttribute("alt") || "") : state.alt;
        state.title = img.getAttribute("title") || "";
        var link = img.closest ? img.closest("a") : null;
        if (link) state.target = link.getAttribute("href") || "";
        var figure = img.closest ? img.closest("figure") : null;
        var figcaption = figure && figure.querySelector("figcaption");
        if (figcaption) state.caption = figcaption.textContent || "";
      }
      if (!state.source) {
        var srcMatch = /\bsrc\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s>]+))/i.exec(raw);
        if (srcMatch) state.source = srcMatch[1] || srcMatch[2] || srcMatch[3] || "";
      }
    }
    if (!state.source && renderedImage) state.source = renderedImage.getAttribute("src") || "";
    return state;
  }

  function markdownImageUrl(value) {
    var url = String(value || "").trim();
    return editorMarkdown.destination(url);
  }

  function markdownImageText(value) {
    return String(value || "").replace(/\\/g, "\\\\").replace(/\]/g, "\\]");
  }

  function buildImageEditor(toolbar, bodyHost, block, element) {
    var original = block.visibleSourceContent || block.content || "";
    var parsed = parseImageEditorState(original, element);
    var valid = false;
    var saveControl = null;

    var layout = document.createElement("div");
    layout.className = "ocr-preview-image-editor-layout";
    var visual = document.createElement("div");
    visual.className = "ocr-preview-image-editor-visual";
    var image = document.createElement("img");
    image.className = "ocr-preview-image-editor-preview";
    image.alt = parsed.alt || "Image preview";
    var previewCaption = document.createElement("div");
    previewCaption.className = "ocr-preview-image-editor-caption";
    visual.appendChild(image);
    visual.appendChild(previewCaption);

    var fields = document.createElement("div");
    fields.className = "ocr-preview-image-editor-fields";

    function field(labelText, value, multiline) {
      var label = document.createElement("label");
      label.className = "ocr-preview-editor-field";
      var name = document.createElement("span");
      name.textContent = labelText;
      var input = multiline ? document.createElement("textarea") : document.createElement("input");
      input.className = multiline
        ? "ocr-preview-editor-textarea ocr-preview-image-caption-input"
        : "ocr-preview-editor-input";
      input.value = value || "";
      label.appendChild(name);
      label.appendChild(input);
      fields.appendChild(label);
      return input;
    }

    var altInput = field("Alt text", parsed.alt, false);
    var sourceInput = field("Image source", parsed.source, false);
    var targetInput = field("Open link", parsed.target, false);
    var titleInput = field("Title", parsed.title, false);
    var captionInput = field("Caption", parsed.caption, true);
    var status = editorStatus();

    function sourceIsValid(value) {
      value = String(value || "").trim();
      if (!value) return false;
      if (value === parsed.source && parsed.renderedSource) return true;
      return security.isSafeImageSrc(value);
    }

    function targetIsValid(value) {
      value = String(value || "").trim();
      return !value || security.isSafeLinkHref(value);
    }

    function formattedContent() {
      var alt = altInput.value.trim();
      var src = sourceInput.value.trim();
      var target = targetInput.value.trim();
      var title = titleInput.value.trim();
      var caption = captionInput.value.trim();
      if (alt === parsed.alt && src === parsed.source && target === parsed.target &&
          title === parsed.title && caption === parsed.caption) {
        return original;
      }
      var core;
      if (parsed.format === "html") {
        var holder = document.createElement("div");
        holder.innerHTML = security.sanitizeHtml(original);
        var originalImage = holder.querySelector("img");
        if (!originalImage) return "";
        originalImage.setAttribute("src", src);
        originalImage.setAttribute("alt", alt);
        if (title) originalImage.setAttribute("title", title);
        else originalImage.removeAttribute("title");

        var link = originalImage.closest ? originalImage.closest("a") : null;
        if (target) {
          if (!link) {
            link = document.createElement("a");
            originalImage.parentNode.insertBefore(link, originalImage);
            link.appendChild(originalImage);
          }
          link.setAttribute("href", target);
        } else if (link && link.parentNode) {
          link.parentNode.insertBefore(originalImage, link);
          link.parentNode.removeChild(link);
          link = null;
        }

        var figure = originalImage.closest ? originalImage.closest("figure") : null;
        var figcaption = figure && figure.querySelector("figcaption");
        if (caption) {
          if (!figure) {
            var imageCore = link || originalImage;
            figure = document.createElement("figure");
            imageCore.parentNode.insertBefore(figure, imageCore);
            figure.appendChild(imageCore);
          }
          if (!figcaption) {
            figcaption = document.createElement("figcaption");
            figure.appendChild(figcaption);
          }
          figcaption.textContent = caption;
        } else if (figcaption && figcaption.parentNode) {
          figcaption.parentNode.removeChild(figcaption);
        }
        core = security.sanitizeHtml(holder.innerHTML).trim();
      } else {
        core = "![" + markdownImageText(alt) + "](" + markdownImageUrl(src);
        if (title) core += " \"" + title.replace(/"/g, "\\\"") + "\"";
        core += ")";
        if (target) core = "[" + core + "](" + markdownImageUrl(target) + ")";
        if (caption) core += "\n\n" + caption;
      }
      return core;
    }

    function refreshPreview() {
      var src = sourceInput.value.trim();
      var sourceOk = sourceIsValid(src);
      var targetOk = targetIsValid(targetInput.value);
      valid = sourceOk && targetOk;
      image.alt = altInput.value.trim() || "Image preview";
      previewCaption.textContent = captionInput.value.trim();
      if (sourceOk) {
        image.hidden = false;
        image.src = (src === parsed.source && parsed.renderedSource) ? parsed.renderedSource : src;
      } else {
        image.hidden = true;
        image.removeAttribute("src");
      }
      setEditorStatus(status,
        valid ? "Image preview ready." : (!sourceOk ? "Enter a safe image source." : "Open link must be an external HTTP(S) URL."),
        !valid);
      if (saveControl) saveControl.refresh();
    }

    [altInput, sourceInput, targetInput, titleInput, captionInput].forEach(function (input) {
      input.addEventListener("input", refreshPreview);
    });
    image.addEventListener("error", function () {
      setEditorStatus(status, "The image could not be previewed here; the safe URL can still be saved.", false);
      if (saveControl) saveControl.refresh();
    });
    image.addEventListener("load", function () {
      if (valid) setEditorStatus(status, "Image preview ready.", false);
    });

    layout.appendChild(visual);
    layout.appendChild(fields);
    bodyHost.classList.add("ocr-preview-image-editor");
    bodyHost.appendChild(layout);
    bodyHost.appendChild(status);
    saveControl = appendEditorActions(toolbar, editTransaction.activeId(), block, formattedContent, function () { return valid; });
    refreshPreview();

    return {
      saveControl: saveControl,
      focus: function () { altInput.focus(); altInput.select(); },
      readContent: formattedContent,
      canSave: function () { return valid; }
    };
  }

  function requestDocumentSave(editor, saveControl) {
    if (!editor || pendingDocumentSave || !editor.isDirty() || editor.isComposing()) return false;
    if (!editor.canSerialize()) {
      editTransaction.setStatus(
        "This edit contains Markdown that must be changed in Source mode.", true);
      return false;
    }
    var content = editor.readContent();
    pendingDocumentSave = {
      token: currentRenderToken,
      content: content
    };
    setActiveEditorPending(true);
    if (saveControl && saveControl.refresh) saveControl.refresh();
    postMessage({
      type: "previewDocumentSave",
      renderToken: currentRenderToken,
      content: content,
      revisionSha256: currentRevisionSha256
    });
    return true;
  }

  function startDocumentEditor(selectAll) {
    if (editTransaction.activeId() === "__document__") {
      var activeBody = document.querySelector(
        '.ocr-preview-document-editor .ocr-preview-rich-editor-body');
      if (activeBody) {
        activeBody.focus();
        if (selectAll) {
          var activeSelection = window.getSelection();
          var activeRange = document.createRange();
          activeRange.selectNodeContents(activeBody);
          activeSelection.removeAllRanges();
          activeSelection.addRange(activeRange);
        }
      }
      return;
    }
    if (!previewShell || !currentRenderToken || transientRenderActive ||
        (!editorMarkdown.canSerialize(preview) &&
         !(currentSourceMarkdown === "" && preview.classList.contains("empty")))) return;
    finishInlineEditor(false);
    hideFloatingToolbar();
    resetCopyBadge();

    var host = document.createElement("div");
    host.className = "ocr-preview-inline-editor ocr-preview-document-editor";
    host.setAttribute("data-editor-kind", "document");
    var bodyHost = document.createElement("div");
    bodyHost.className = "ocr-preview-editor";
    host.appendChild(bodyHost);
    previewShell.insertBefore(host, overlayScrollbar || null);

    editTransaction.open({
      id: "__document__",
      block: null,
      host: host,
      originals: [preview],
      originalDisplays: [preview.style.display || ""]
    });

    var saveControl = null;
    var editor = createRichEditor({
      bodyHost: bodyHost,
      source: currentSourceMarkdown,
      includeContentInState: true,
      onStateChanged: function (state) {
        var content = String(state.content || "");
        setActiveEditorState("document", "", state.dirty, state.composing,
          state.canSave, !!pendingDocumentSave, content.length, /\S/.test(content));
      }
    });
    var documentStatus = document.createElement("div");
    documentStatus.className = "ocr-preview-editor-status ocr-preview-document-editor-status";
    documentStatus.setAttribute("role", "status");
    documentStatus.setAttribute("aria-live", "polite");
    bodyHost.appendChild(documentStatus);

    saveControl = {
      refresh: function () {
        editor.refreshActions();
      },
      save: function () {
        saveControl.refresh();
        requestDocumentSave(editor, saveControl);
      }
    };
    editor.setActions({
      save: saveControl.save,
      cancel: function () {
        postMessage({ type: "previewDocumentCancel", renderToken: currentRenderToken });
        finishInlineEditor(true);
      },
      showCapsule: false,
      canRestore: false,
      isPending: function () { return !!pendingDocumentSave; }
    });
    saveControl.refresh();
    editTransaction.setEditorHandle({
      id: "__document__",
      cleanup: editor.cleanup,
      saveControl: saveControl,
      saveHandler: saveControl.save
    });
    setActiveEditorState("document", "", false, false, true, false,
      currentSourceMarkdown.length, /\S/.test(currentSourceMarkdown));

    host.addEventListener("keydown", function (event) {
      if (event.isComposing || editor.isComposing()) return;
      if (event.key === "Escape") {
        event.preventDefault();
        event.stopPropagation();
        if (pendingDocumentSave) return;
        postMessage({ type: "previewDocumentCancel", renderToken: currentRenderToken });
        finishInlineEditor(true);
      } else if (event.ctrlKey && !event.shiftKey && event.key.toLowerCase() === "s") {
        event.preventDefault();
        saveControl.save();
      }
    });
    window.setTimeout(function () {
      editor.focus();
      if (selectAll) {
        var selection = window.getSelection();
        var range = document.createRange();
        range.selectNodeContents(editor.body);
        selection.removeAllRanges();
        selection.addRange(range);
      }
    }, 0);
  }

  function startInlineEditor(id) {
    id = String(id || "");
    var block = findBlockById(id);
    var elements = findBlockElements(id);
    var element = elements.length ? elements[0] : null;
    if (!id || !block || !element || !blockSupportsInlineEditing(block)) {
      applyBlockState();
      postMessage({ type: "previewBlockEditFailed", id: id, renderToken: currentRenderToken });
      return;
    }
    if (editTransaction.activeId() === id && editTransaction.activeHost()) return;
    finishInlineEditor(false);
    selectedBlockId = id;
    hideFloatingToolbar();
    resetCopyBadge();

    var host = document.createElement("div");
    host.className = "ocr-preview-inline-editor ocr-preview-linked-block is-editing";
    host.setAttribute("data-block-id", id);

    var bodyHost = document.createElement("div");
    bodyHost.className = "ocr-preview-editor";

    var originalDisplays = elements.map(function (original) {
      return original.style.display || "";
    });
    editTransaction.open({
      id: id,
      block: block,
      host: host,
      originals: elements,
      originalDisplays: originalDisplays
    });

    var kind = blockMapper.kindOf(block);
    var toolbar = null;
    if (kind !== "text" && kind !== "heading") {
      toolbar = document.createElement("div");
      toolbar.className = "ocr-preview-inline-editor-toolbar";
      host.appendChild(toolbar);
    }
    host.appendChild(bodyHost);
    var editor;
    if (kind === "formula") editor = buildFormulaEditor(toolbar, bodyHost, block, element);
    else if (kind === "table") editor = buildTableEditor(toolbar, bodyHost, block, element);
    else if (kind === "image") editor = buildImageEditor(toolbar, bodyHost, block, element);
    else editor = buildTextEditor(bodyHost, block, element);

    if (kind !== "text" && kind !== "heading") {
      var markSpecialEditorDirty = function () {
        setActiveEditorState("block", id, true, false, true, editTransaction.hasPending());
      };
      host.addEventListener("input", markSpecialEditorDirty, true);
      host.addEventListener("change", markSpecialEditorDirty, true);
      setActiveEditorState("block", id, false, false, true, editTransaction.hasPending());
    }

    var saveHandler = function () {
      if (editor.validateBeforeSave && !editor.validateBeforeSave()) return;
      if (!editor.canSave()) {
        editTransaction.setStatus(
          "This edit contains Markdown that must be changed in Source mode.", true);
        return;
      }
      commitPreviewBlockSave(id, block, editor.readContent());
    };

    element.parentNode.insertBefore(host, element);
    editTransaction.setEditorHandle({
      id: id,
      cleanup: editor.cleanup,
      saveControl: editor.saveControl,
      saveHandler: saveHandler
    });

    host.addEventListener("keydown", function (event) {
      if (event.key === "Escape") {
        event.preventDefault();
        event.stopPropagation();
        if (editTransaction.hasPending()) return;
        postMessage({ type: "previewBlockCancel", id: id, renderToken: currentRenderToken });
        finishInlineEditor(true);
      } else if (event.ctrlKey && !event.shiftKey && event.key.toLowerCase() === "s") {
        event.preventDefault();
        editTransaction.triggerSave();
      }
    });

    window.setTimeout(function () {
      if (editor.focus) editor.focus();
      applyBlockState({ ensureVisible: true });
    }, 0);
  }

  function requestPreviewEdit(id) {
    id = String(id || "");
    if (!id) return;
    setPreviewSelection(id, true);
    postMessage({ type: "previewBlockEdit", id: id, renderToken: currentRenderToken });
    startInlineEditor(id);
  }

  function setPreviewEditing(id) {
    id = String(id || "");
    if (!id) {
      finishInlineEditor(true);
      applyBlockState();
      return;
    }
    startInlineEditor(id);
  }

  function bindBlockElement(element, block) {
    element.addEventListener("mouseenter", function () {
      clearToolbarHideTimer();
      setPreviewHover(block.id);
      postMessage({ type: "previewBlockHover", id: block.id });
      syncFloatingToolbar();
    });
    element.addEventListener("mouseleave", function () {
      scheduleHoverClear(block.id);
    });
    element.addEventListener("click", function (event) {
      if (isActionOrEditorTarget(event.target)) return;
      setPreviewSelection(block.id, false);
      postMessage({ type: "previewBlockSelect", id: block.id });
      syncFloatingToolbar();
    });
    element.addEventListener("dblclick", function (event) {
      if (isActionOrEditorTarget(event.target)) return;
      if (!blockSupportsInlineEditing(block)) return;
      event.preventDefault();
      requestPreviewEdit(block.id);
    });
    element.addEventListener("keydown", function (event) {
      if ((event.key === "F2" || (event.ctrlKey && event.key === "Enter")) &&
          blockSupportsInlineEditing(block)) {
        event.preventDefault();
        requestPreviewEdit(block.id);
      } else if (event.key === "Enter" || event.key === " ") {
        event.preventDefault();
        setPreviewSelection(block.id, false);
        postMessage({ type: "previewBlockSelect", id: block.id });
        syncFloatingToolbar();
      }
    });
  }

  function addBlockAlias(element, block) {
    if (!element || !block || !block.id) return;
    var aliases = (element.getAttribute("data-linked-block-ids") || "")
      .split("\n")
      .filter(function (id) { return !!id; });
    if (aliases.indexOf(block.id) === -1) aliases.push(block.id);
    element.setAttribute("data-linked-block-ids", aliases.join("\n"));
    element._ocrPreviewBlockIds = null;
  }

  function decorateBlockElement(element, block) {
    element.classList.add("ocr-preview-linked-block");
    if (block.edited) element.classList.add("is-edited");
    element.setAttribute("data-block-id", block.id);
    element._ocrPreviewBlockIds = new Set([block.id]);
    element.setAttribute("data-block-order", String(block.order || ""));
    element.setAttribute("data-block-label", block.displayLabel || block.label || "");
    if (!element.hasAttribute("tabindex")) element.setAttribute("tabindex", "0");
    if (!element.getAttribute("title")) {
      element.setAttribute("title", "#" + block.order + " " + (block.displayLabel || block.label || "Block"));
    }
    bindBlockElement(element, block);
  }

  function decorateRenderedMarkdownWithBlocks(blocks) {
    var mapping = blockMapper.map(blocks, currentSourceMarkdown);
    mapping.assignments.forEach(function (assignment) {
      assignment.block.visibleSourceContent = assignment.sourceContent;
      assignment.block.visibleSourceStart = assignment.sourceStart;
      assignment.block.visibleSourceEnd = assignment.sourceEnd;
      assignment.nodes.forEach(function (node) {
        decorateBlockElement(node, assignment.block);
      });
    });
    mapping.aliases.forEach(function (alias) {
      if (typeof alias.sourceContent === "string") {
        alias.block.visibleSourceContent = alias.sourceContent;
        alias.block.visibleSourceStart = alias.sourceStart;
        alias.block.visibleSourceEnd = alias.sourceEnd;
      }
      alias.nodes.forEach(function (node) { addBlockAlias(node, alias.block); });
    });
  }

  function render(payload) {
    if (!payload || payload.type !== "render") return;
    previewState = "content";
    transientRenderActive = false;
    transientUserScrolledBack = false;
    programmaticTransientScrollTarget = -1;
    lastTransientScrollTop = 0;
    var generation = ++renderGeneration;
    reportPreviewSelectionState(true);
    // Set the token before validating the payload so every render failure can
    // be attributed to the render that produced it. The native host uses this
    // value to ignore stale errors from an older document.
    currentRenderToken = String(payload.renderToken || "");
    lastMetricsKey = "";
    markdownRenderer.destroy();
    finishInlineEditor(false);
    clearToolbarHideTimer();
    resetOverlayScrollbarForRender();
    floatingToolbar = null;
    toolbarBlockId = "";
    toolbarHovering = false;

    if (typeof payload.markdown !== "string") {
      setEmpty();
      return;
    }
    if (payload.markdown.length > 2 * 1024 * 1024) {
      setError("Markdown is too large to preview.");
      postMessage({ type: "renderError", recordId: payload.recordId || -1,
        renderToken: currentRenderToken,
        message: "Markdown is too large to preview." });
      return;
    }

    currentRecordId = typeof payload.recordId === "number" ? payload.recordId : -1;
    currentSourceMarkdown = typeof payload.sourceMarkdown === "string"
      ? payload.sourceMarkdown
      : payload.markdown;
    currentSourceMarkdown = String(currentSourceMarkdown || "").replace(/\r\n?/g, "\n");
    currentCanonicalSource = String(payload.canonicalSource || "markdown-body-lf");
    currentOffsetUnit = String(payload.offsetUnit || "utf16-code-unit");
    currentRevisionSha256 = String(payload.revisionSha256 || "");
    currentBlocks = blockMapper.normalizeBlocks(payload.blocks);
    hoveredBlockId = String(payload.hoveredBlockId || "");
    selectedBlockId = String(payload.selectedBlockId || "");
    if (!payload.markdown.trim()) {
      setEmpty("empty");
      return;
    }

    try {
      preview.className = "markdown-body" + (payload.compactLayout ? " compact-preview" : "");
      markdownRenderer.renderInto(preview, payload.markdown, generation);
      security.observeRenderedImages(
        preview, generation, currentRecordId, currentRenderToken,
        function (candidate) { return candidate === renderGeneration; },
        postMessage);
      if (payload.blocksTruncated) {
        var limitNotice = document.createElement("div");
        limitNotice.className = "ocr-preview-block-limit-notice";
        limitNotice.textContent = "Block interactions were limited for this large document; Markdown rendering is complete.";
        preview.insertBefore(limitNotice, preview.firstChild);
      }
      if (currentBlocks.length) {
        decorateRenderedMarkdownWithBlocks(currentBlocks);
        applyBlockState();
        if (payload.editingBlockId) setPreviewEditing(String(payload.editingBlockId));
      }
      resetCopyBadge();
      preview.scrollTop = 0;
      scheduleContentMetrics();
    } catch (error) {
      var message = error && error.message ? error.message : String(error);
      setError(message);
      postMessage({ type: "renderError", recordId: currentRecordId,
        renderToken: currentRenderToken, message: message });
    }
  }

  function renderTransient(payload) {
    if (!payload || payload.type !== "renderTransient" ||
        String(payload.renderToken || "") !== currentRenderToken || activeEditorState) return;
    if (typeof payload.markdown !== "string") return;
    previewState = "content";
    if (payload.markdown.length > 2 * 1024 * 1024) {
      postMessage({ type: "renderError", recordId: currentRecordId,
        renderToken: currentRenderToken,
        message: "Markdown is too large to preview." });
      return;
    }

    transientRenderActive = true;
    resetCopyBadge();

    var scrollTop = preview.scrollTop;
    var maxScrollBefore = Math.max(0, preview.scrollHeight - preview.clientHeight);
    var wasAtBottom = (maxScrollBefore - scrollTop) <= 24;
    var generation = ++renderGeneration;
    lastMetricsKey = "";
    markdownRenderer.destroy();
    clearToolbarHideTimer();
    resetOverlayScrollbarForRender();
    floatingToolbar = null;
    toolbarBlockId = "";
    toolbarHovering = false;

    try {
      if (!payload.markdown.trim()) {
        setEmpty("empty");
      } else {
        preview.className = "markdown-body" + (payload.compactLayout ? " compact-preview" : "");
        markdownRenderer.renderInto(preview, payload.markdown, generation);
        security.observeRenderedImages(
          preview, generation, currentRecordId, currentRenderToken,
          function (candidate) { return candidate === renderGeneration; },
          postMessage);
      }
      var maxScrollAfter = Math.max(0, preview.scrollHeight - preview.clientHeight);
      var targetScroll = (!transientUserScrolledBack && wasAtBottom)
        ? maxScrollAfter
        : Math.min(scrollTop, maxScrollAfter);
      programmaticTransientScrollTarget = targetScroll;
      preview.scrollTop = targetScroll;
      lastTransientScrollTop = preview.scrollTop;
      scheduleContentMetrics();
    } catch (error) {
      var message = error && error.message ? error.message : String(error);
      setError(message);
      postMessage({ type: "renderError", recordId: currentRecordId,
        renderToken: currentRenderToken, message: message });
    }
  }

  function handleHostMessage(data) {
    if (!data || typeof data.type !== "string") return;
    if (data.type === "setLanguage") {
      uiLanguage = data.language === "zh" ? "zh" : "en";
      document.documentElement.lang = uiLanguage === "zh" ? "zh-CN" : "en";
      // 只重设本脚本自己生成的提示节点；已渲染的正文/块内容一律保持原样。
      // 既不能用 recordId/blocks 推断，也不能用 querySelector 找 class：
      // 正文允许原始 HTML，用户内容里的 ".empty-state" 会把整段正文清掉。
      if (previewState === "empty" || previewState === "unselected") {
        setEmpty(previewState);
      } else if (previewState === "error") {
        setError(lastErrorText);
      }
      applyFloatingToolbarLanguage();
      applyCopyBadgeLanguage();
      return;
    }
    if (data.type === "prepareStructuredSelection") {
      var structured = window.ZenCropStructuredSelection;
      try {
        if (!structured || typeof structured.prepare !== "function") throw new Error("structured_selection_unavailable");
        postMessage({
          type: "structuredSelectionPrepared",
          token: String(data.token || ""),
          generation: Number(data.generation || 0),
          success: true,
          planJson: structured.prepare(data),
          errorCode: ""
        });
      } catch (error) {
        postMessage({
          type: "structuredSelectionPrepared",
          token: String(data.token || ""),
          generation: Number(data.generation || 0),
          success: false,
          planJson: "",
          errorCode: String(error && (error.code || error.message) || "conversion_failed")
        });
      }
      return;
    }
    if (data.type === "preparePreviewSelection") {
      var previewStructured = window.ZenCropStructuredSelection;
      try {
        if (!previewStructured || typeof previewStructured.preparePreviewSelection !== "function") {
          throw new Error("structured_selection_unavailable");
        }
        data.currentSelectionGeneration = previewSelectionGeneration;
        postMessage({
          type: "structuredSelectionPrepared",
          token: String(data.token || ""),
          generation: Number(data.generation || 0),
          success: true,
          planJson: previewStructured.preparePreviewSelection(
            data, preview, currentSourceMarkdown, !!activeEditorState),
          errorCode: ""
        });
      } catch (error) {
        postMessage({
          type: "structuredSelectionPrepared",
          token: String(data.token || ""),
          generation: Number(data.generation || 0),
          success: false,
          planJson: "",
          errorCode: String(error && (error.code || error.message) || "preview_selection_failed")
        });
      }
      return;
    }
    if (data.type === "setPreviewFontSize") {
      var fontSize = Number(data.fontSize);
      if (!isFinite(fontSize)) fontSize = 14;
      fontSize = Math.max(8, Math.min(32, fontSize));
      (previewShell || preview).style.setProperty("--preview-font-size", fontSize + "px");
      scheduleContentMetrics();
      return;
    }
    if (data.type === "previewScrollbarBoundaryEnter") {
      setOverlayScrollbarBoundaryHover("native", true);
      return;
    }
    if (data.type === "previewScrollbarBoundaryLeave") {
      setOverlayScrollbarBoundaryHover("native", false);
      return;
    }
    if (data.type === "render") {
      render(data);
      return;
    }
    if (data.type === "renderTransient") {
      renderTransient(data);
      return;
    }
    if (data.type === "setPreviewHover") {
      setPreviewHover(data.id || "");
      return;
    }
    if (data.type === "setPreviewSelection") {
      setPreviewSelection(data.id || "", !!data.ensureVisible);
      return;
    }
    if (data.type === "setPreviewEditing") {
      setPreviewEditing(data.id || "");
      return;
    }
    if (data.type === "setPreviewDocumentEditing") {
      if (data.editing) startDocumentEditor(!!data.selectAll);
      else if (activeEditorState && activeEditorState.kind === "document") finishInlineEditor(true);
      return;
    }
    if (data.type === "requestPreviewEditorSave") {
      editTransaction.triggerSave();
      return;
    }
    if (data.type === "requestPreviewEditorCancel") {
      if (!activeEditorState || activeEditorState.pending) return;
      if (activeEditorState.kind === "document") {
        postMessage({ type: "previewDocumentCancel", renderToken: currentRenderToken });
      } else {
        postMessage({
          type: "previewBlockCancel",
          id: activeEditorState.id,
          renderToken: currentRenderToken
        });
      }
      finishInlineEditor(true);
      return;
    }
    if (data.type === "previewDocumentSaveResult") {
      if (!pendingDocumentSave || String(data.renderToken || "") !== pendingDocumentSave.token) return;
      var documentPending = pendingDocumentSave;
      pendingDocumentSave = null;
      setActiveEditorPending(false);
      editTransaction.refreshControl();
      if (data.success) {
        currentSourceMarkdown = documentPending.content;
        finishInlineEditor(true);
      } else {
        var documentMessages = {
          stale_target: "The preview changed before this document could be saved.",
          invalid_request: "The document no longer matches the rendered Markdown.",
          empty_text: "Enter text to translate.",
          too_large: "Text must not exceed 100,000 UTF-16 code units.",
          busy: "Finish the current translation before saving this edit.",
          persist_failed: "The document could not be saved. Your text is still available in the editor."
        };
        editTransaction.setStatus(
          documentMessages[data.errorCode] || documentMessages.persist_failed, true);
      }
      return;
    }
    if (data.type === "previewBlockSaveResult") {
      var pending = editTransaction.takeSaveResult(data);
      if (!pending) return;
      if (data.success) {
        pending.block.content = pending.content;
        pending.block.searchText = blockMapper.normalizeText(pending.content);
        pending.block.visibleSourceContent = pending.content;
        pending.block.edited = true;
        finishInlineEditor(true);
      } else {
        var messages = {
          stale_target: "The preview changed before this save completed. Reopen the editor and try again.",
          invalid_request: "The edit no longer matches the source document.",
          persist_failed: "The edit could not be saved. Your text is still available in the editor.",
          rollback_failed: "Saving failed and automatic recovery was incomplete. Stop editing and inspect the output files."
        };
        editTransaction.setStatus(messages[data.errorCode] || messages.persist_failed, true);
        editTransaction.refreshControl();
      }
      return;
    }
    if (data.type === "previewBlockRestoreResult") {
      var restorePending = editTransaction.takeRestoreResult(data);
      if (!restorePending) return;
      if (data.success) {
        finishInlineEditor(true);
      } else {
        var restoreMessages = {
          stale_target: "The preview changed before the restore completed. Reopen the editor and try again.",
          restore_unavailable: "The original OCR result is not available for this block. Run OCR again to recreate it.",
          invalid_request: "The edited source changed before it could be restored. Reopen the editor and try again.",
          persist_failed: "The original OCR result could not be restored. Your edited content was preserved.",
          rollback_failed: "Restoring failed and automatic recovery was incomplete. Stop editing and inspect the output files."
        };
        editTransaction.setStatus(restoreMessages[data.errorCode] || restoreMessages.persist_failed, true);
        editTransaction.refreshControl();
      }
      return;
    }
  }

  // ---- Read-only copy badge (no block list) -------------------------------
  //
  // Only the block-list-less render gets this affordance: with blocks the
  // floating toolbar already copies per block, and while an editor is open the
  // document is being changed under the pointer. The button lives outside
  // #preview, so the document's own nodes and attributes are untouched.
  var copyBadge = document.getElementById("preview-copy-badge");
  var copyBadgeTarget = null;   // { kind, node }
  var copyBadgeHovered = false;
  var copyBadgeFrozen = false;  // pointer down: a selection drag owns the surface
  var copyBadgeFrame = 0;
  var copyBadgeFeedbackTimer = 0;
  var copyBadgePointer = null;  // last pointer position inside the preview
  var kCopyBadgeHysteresis = 6;
  var kCopyBadgeFeedbackMs = 1600;

  function copyBadgeEligible() {
    return previewState === "content" && !currentBlocks.length && !activeEditorState;
  }

  function applyCopyBadgeLanguage() {
    if (!copyBadge) return;
    var label = t("Copy block content", "复制块内容");
    if (copyBadge.getAttribute("data-state") === "copied") {
      label = t("Copied", "已复制");
    } else if (copyBadge.getAttribute("data-state") === "error") {
      label = t("Copy failed; click to retry", "复制失败，点击重试");
    }
    copyBadge.setAttribute("aria-label", label);
    copyBadge.title = label;
  }

  function resetCopyBadge() {
    copyBadgeTarget = null;
    copyBadgeHovered = false;
    hideCopyBadge();
  }

  function hideCopyBadge() {
    if (copyBadgeFeedbackTimer) {
      window.clearTimeout(copyBadgeFeedbackTimer);
      copyBadgeFeedbackTimer = 0;
    }
    if (copyBadge) {
      copyBadge.hidden = true;
      copyBadge.removeAttribute("data-state");
      copyBadge.textContent = "";
      applyCopyBadgeLanguage();
    }
  }

  function copyBadgeCodeText(code) {
    // The renderer appends exactly one newline to a fenced block's content.
    return String(code && code.textContent || "").replace(/\n$/, "");
  }

  function copyBadgeTableText(table) {
    var serializer = window.ZenCropPreviewEditorMarkdown;
    var wrapper = table.closest ? table.closest(".table-scroll") : null;
    if (serializer && typeof serializer.serialize === "function") {
      try {
        var markdown = serializer.serialize(wrapper || table);
        if (markdown && String(markdown).trim()) return String(markdown).replace(/\s+$/, "");
      } catch (_) {
        // Fall through to the plain-text form.
      }
    }
    // Merged cells (or an unavailable serializer): one line per row, cells
    // separated by a tab so the fallback stays readable and re-importable.
    var lines = [];
    Array.prototype.slice.call(table.rows || []).forEach(function (row) {
      var values = [];
      Array.prototype.slice.call(row.cells || []).forEach(function (cell) {
        values.push(String(cell.innerText || "").replace(/\s+/g, " ").trim());
      });
      lines.push(values.join("\t"));
    });
    return lines.join("\n");
  }

  function resolveCopyBadgeTarget(node) {
    while (node && node !== preview) {
      if (node.nodeType === 1) {
        var element = node;
        var tag = element.nodeName.toLowerCase();
        if (tag === "pre" && element.querySelector(":scope > code")) {
          return { kind: "code", node: element };
        }
        if (tag === "table") {
          return { kind: "table", node: element.closest(".table-scroll") || element };
        }
        if (tag === "div" && element.classList &&
            element.classList.contains("table-scroll") &&
            element.querySelector(":scope > table")) {
          return { kind: "table", node: element };
        }
        if (element.getAttribute && element.getAttribute("data-tex") &&
            element.classList && element.classList.contains("math-display")) {
          return { kind: "formula", node: element };
        }
      }
      node = node.parentNode;
    }
    return null;
  }

  function copyBadgeSourceFromPoint(x, y) {
    if (!preview) return null;
    var rect = preview.getBoundingClientRect();
    if (x < rect.left || x > rect.right || y < rect.top || y > rect.bottom) return null;
    var element = document.elementFromPoint(x, y);
    if (!element) return null;
    return preview.contains(element) ? resolveCopyBadgeTarget(element) : null;
  }

  function positionCopyBadge(target) {
    if (!copyBadge || !previewShell || !target) return;
    var shellRect = previewShell.getBoundingClientRect();
    var anchorRect = target.node.getBoundingClientRect();
    var width = copyBadge.offsetWidth || 24;
    var height = copyBadge.offsetHeight || 22;
    var margin = 4;
    var top = Math.max(anchorRect.top, shellRect.top) - shellRect.top + margin;
    var left = anchorRect.right - shellRect.left - width;
    // A block that has scrolled out of the viewport loses the badge.
    if (anchorRect.bottom < shellRect.top + margin ||
        anchorRect.top > shellRect.bottom - margin) {
      copyBadge.hidden = true;
      return;
    }
    left = Math.max(margin, Math.min(left, shellRect.width - width - margin));
    top = Math.max(margin, Math.min(top, shellRect.height - height - margin));
    var deltaX = Math.abs(parseFloat(copyBadge.style.left || "NaN") - left);
    var deltaY = Math.abs(parseFloat(copyBadge.style.top || "NaN") - top);
    if (!(deltaX <= kCopyBadgeHysteresis && deltaY <= kCopyBadgeHysteresis)) {
      copyBadge.style.left = left + "px";
      copyBadge.style.top = top + "px";
    }
    copyBadge.hidden = false;
  }

  function syncCopyBadge() {
    if (!copyBadge) return;
    if (!copyBadgeEligible() || (copyBadgeTarget && !preview.contains(copyBadgeTarget.node))) {
      resetCopyBadge();
      return;
    }
    if (copyBadgeFrozen) return;
    if (copyBadgeTarget && (copyBadgeHovered || document.activeElement === copyBadge)) {
      positionCopyBadge(copyBadgeTarget);
      return;
    }
    var candidate = copyBadgePointer &&
      copyBadgeSourceFromPoint(copyBadgePointer.x, copyBadgePointer.y);
    if (!candidate || !copyBadgeTarget || candidate.node !== copyBadgeTarget.node) {
      hideCopyBadge();
      copyBadgeTarget = candidate;
    }
    if (copyBadgeTarget) positionCopyBadge(copyBadgeTarget);
  }

  function scheduleCopyBadgeSync() {
    if (copyBadgeFrame) return;
    copyBadgeFrame = window.requestAnimationFrame(function () {
      copyBadgeFrame = 0;
      syncCopyBadge();
    });
  }

  function showCopyBadgeFeedback(target, state) {
    if (!copyBadge || copyBadgeTarget !== target || !target) return;
    copyBadge.setAttribute("data-state", state);
    copyBadge.textContent = state === "copied" ? "\u2713" : "!";
    applyCopyBadgeLanguage();
    if (copyBadgeFeedbackTimer) window.clearTimeout(copyBadgeFeedbackTimer);
    copyBadgeFeedbackTimer = window.setTimeout(function () {
      copyBadgeFeedbackTimer = 0;
      if (!copyBadge) return;
      copyBadge.removeAttribute("data-state");
      copyBadge.textContent = "";
      applyCopyBadgeLanguage();
    }, kCopyBadgeFeedbackMs);
  }

  function copyCopyBadgeTarget() {
    var target = copyBadgeTarget;
    if (!target || !preview.contains(target.node)) return;
    var text;
    if (target.kind === "code") {
      text = copyBadgeCodeText(target.node.querySelector(":scope > code"));
    } else if (target.kind === "table") {
      text = copyBadgeTableText(target.node.matches("table")
        ? target.node : target.node.querySelector(":scope > table"));
    } else {
      text = "$$\n" + target.node.getAttribute("data-tex") + "\n$$";
    }
    if (!text) return;
    // Late feedback must not land on another block or another render.
    clipboardWriteText(text, function (ok) {
      showCopyBadgeFeedback(target, ok ? "copied" : "error");
    });
  }

  if (copyBadge) {
    copyBadge.addEventListener("pointerenter", function () {
      copyBadgeHovered = true;
    });
    copyBadge.addEventListener("pointerleave", function (event) {
      copyBadgeHovered = false;
      copyBadgePointer = preview.contains(event.relatedTarget)
        ? { x: event.clientX, y: event.clientY } : null;
      scheduleCopyBadgeSync();
    });
    copyBadge.addEventListener("pointerdown", function (event) {
      // Keep the preview's own drag handling out of the badge's click.
      event.stopPropagation();
    });
    copyBadge.addEventListener("click", function (event) {
      event.preventDefault();
      event.stopPropagation();
      copyCopyBadgeTarget();
    });
    copyBadge.addEventListener("blur", function () {
      copyBadgeHovered = false;
      scheduleCopyBadgeSync();
    });
    applyCopyBadgeLanguage();
  }

  preview.addEventListener("pointermove", function (event) {
    copyBadgePointer = { x: event.clientX, y: event.clientY };
    if (!copyBadgeFrozen) scheduleCopyBadgeSync();
  }, { passive: true });
  preview.addEventListener("pointerdown", function () {
    // A selection drag owns the surface: freeze the badge instead of chasing
    // every selectionchange frame.
    copyBadgeFrozen = true;
    if (copyBadge) copyBadge.hidden = true;
  });
  var endCopyBadgeGesture = function () {
    if (!copyBadgeFrozen) return;
    copyBadgeFrozen = false;
    scheduleCopyBadgeSync();
  };
  window.addEventListener("pointerup", endCopyBadgeGesture);
  window.addEventListener("pointercancel", endCopyBadgeGesture);
  window.addEventListener("blur", endCopyBadgeGesture);
  preview.addEventListener("pointerleave", function (event) {
    copyBadgePointer = null;
    if (!copyBadge || !copyBadge.contains(event.relatedTarget)) scheduleCopyBadgeSync();
  });

  preview.addEventListener("wheel", function (event) {
    if (!transientRenderActive || event.ctrlKey) return;
    var maxScroll = Math.max(0, preview.scrollHeight - preview.clientHeight);
    if (event.deltaY < 0 && maxScroll > 0) {
      transientUserScrolledBack = true;
    } else if (event.deltaY > 0) {
      if (maxScroll - preview.scrollTop <= 24) {
        transientUserScrolledBack = false;
      }
    }
  }, { passive: true });
  preview.addEventListener("scroll", function () {
    if (transientRenderActive) {
      var curTop = preview.scrollTop;
      if (programmaticTransientScrollTarget >= 0 &&
          Math.abs(curTop - programmaticTransientScrollTarget) <= 2) {
        programmaticTransientScrollTarget = -1;
      } else {
        var maxScroll = Math.max(0, preview.scrollHeight - preview.clientHeight);
        if (maxScroll - curTop <= 8) {
          // Still pinned at the bottom (including when window auto-resize grows
          // clientHeight and Chromium clamps scrollTop downward).
          transientUserScrolledBack = false;
        } else if (curTop + 1 < lastTransientScrollTop) {
          transientUserScrolledBack = true;
        } else if (maxScroll - curTop > 24) {
          transientUserScrolledBack = true;
        }
      }
      lastTransientScrollTop = curTop;
    }
    syncFloatingToolbar();
    syncOverlayScrollbar();
    scheduleCopyBadgeSync();
  });
  preview.addEventListener("mousemove", function (event) {
    var rect = preview.getBoundingClientRect();
    setOverlayScrollbarBoundaryHover(
      "preview",
      event.clientX >= rect.right - kOverlayScrollbarBoundaryWidth);
  });
  preview.addEventListener("mouseleave", function () {
    setOverlayScrollbarBoundaryHover("preview", false);
  });
  if (overlayScrollbar) {
    overlayScrollbar.addEventListener("pointerdown", beginOverlayScrollbarDrag);
    overlayScrollbar.addEventListener("pointermove", moveOverlayScrollbarDrag);
    overlayScrollbar.addEventListener("pointerup", endOverlayScrollbarDrag);
    overlayScrollbar.addEventListener("pointercancel", endOverlayScrollbarDrag);
    overlayScrollbar.addEventListener("lostpointercapture", function (event) {
      if (event.pointerId !== overlayScrollbarDragPointerId) return;
      overlayScrollbarDragPointerId = -1;
      overlayScrollbarDragOffset = 0;
      deferOverlayScrollbarHide(kOverlayScrollbarHideDelay);
    });
    overlayScrollbar.addEventListener("pointerenter", function () {
      overlayScrollbarPointerHovered = true;
      clearOverlayScrollbarBoundaryHoverTimer();
      clearOverlayScrollbarHideTimer();
      revealOverlayScrollbar();
    });
    overlayScrollbar.addEventListener("pointerleave", function () {
      overlayScrollbarPointerHovered = false;
      deferOverlayScrollbarHide(kOverlayScrollbarHideDelay);
    });
  }
  window.addEventListener("resize", function () {
    syncFloatingToolbar();
    syncOverlayScrollbar();
    scheduleCopyBadgeSync();
    if (isOverlayScrollbarBoundaryHovered()) {
      scheduleOverlayScrollbarReveal();
    }
  });
  document.addEventListener("selectionchange", function () {
    reportPreviewSelectionState(false);
  });

  if (window.chrome && window.chrome.webview) {
    window.chrome.webview.addEventListener("message", function (event) {
      handleHostMessage(event.data);
    });
    postMessage({ type: "ready" });
  }
})();
