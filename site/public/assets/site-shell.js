/* Shared accessible navigation, clipboard, and live-status shell for LumaCinema static site */
(function () {
  "use strict";

  let announceTimer = null;

  function ensureAnnouncer() {
    let announcer = document.getElementById("luma-status-announcer");
    if (!announcer) {
      announcer = document.createElement("div");
      announcer.id = "luma-status-announcer";
      announcer.className = "sr-only";
      announcer.setAttribute("role", "status");
      announcer.setAttribute("aria-live", "polite");
      announcer.setAttribute("aria-atomic", "true");
      document.body.appendChild(announcer);
    }
    return announcer;
  }

  function announce(message) {
    if (!message) return;
    const announcer = ensureAnnouncer();
    if (announceTimer) {
      clearTimeout(announceTimer);
    }
    announcer.textContent = "";
    announceTimer = setTimeout(function () {
      announcer.textContent = message;
    }, 20);
  }

  function fallbackCopy(text) {
    const previouslyFocused = document.activeElement;
    const textarea = document.createElement("textarea");
    textarea.value = text;
    textarea.setAttribute("readonly", "");
    textarea.style.position = "fixed";
    textarea.style.opacity = "0";
    textarea.style.pointerEvents = "none";
    document.body.appendChild(textarea);
    textarea.select();
    let ok = false;
    try {
      ok = document.execCommand("copy");
    } catch (_err) {
      ok = false;
    }
    document.body.removeChild(textarea);
    if (previouslyFocused && typeof previouslyFocused.focus === "function") {
      try {
        previouslyFocused.focus({ preventScroll: true });
      } catch (_focusErr) {
        previouslyFocused.focus();
      }
    }
    return ok;
  }

  function copyText(text) {
    if (navigator.clipboard && typeof navigator.clipboard.writeText === "function") {
      return navigator.clipboard.writeText(text).catch(function () {
        if (!fallbackCopy(text)) {
          throw new Error("Clipboard write failed");
        }
      });
    }
    return new Promise(function (resolve, reject) {
      if (fallbackCopy(text)) {
        resolve();
      } else {
        reject(new Error("Clipboard unavailable"));
      }
    });
  }

  function initMobileNav() {
    const toggleBtn = document.getElementById("mobile-nav-toggle");
    const panel = document.getElementById("mobile-nav-panel");
    if (!toggleBtn || !panel) return;

    const navRoot = toggleBtn.closest("nav") || toggleBtn.parentElement;
    const menuIcon = toggleBtn.querySelector("[data-menu-icon]");

    function setExpanded(expanded) {
      toggleBtn.setAttribute("aria-expanded", expanded ? "true" : "false");
      panel.hidden = !expanded;
      if (menuIcon) {
        menuIcon.textContent = expanded ? "close" : "menu";
      }
    }

    function isExpanded() {
      return toggleBtn.getAttribute("aria-expanded") === "true";
    }

    setExpanded(false);

    toggleBtn.addEventListener("click", function () {
      setExpanded(!isExpanded());
    });

    document.addEventListener("keydown", function (event) {
      if (event.key === "Escape" && isExpanded()) {
        event.preventDefault();
        setExpanded(false);
        toggleBtn.focus();
      }
    });

    document.addEventListener("pointerdown", function (event) {
      if (!isExpanded()) return;
      if (navRoot && !navRoot.contains(event.target)) {
        setExpanded(false);
      }
    });

    panel.querySelectorAll('a[href^="#"]').forEach(function (anchor) {
      anchor.addEventListener("click", function () {
        if (isExpanded()) {
          setExpanded(false);
        }
      });
    });

    const desktopMedia = window.matchMedia("(min-width: 768px)");
    function handleBreakpointChange(e) {
      if (e.matches && isExpanded()) {
        setExpanded(false);
      }
    }
    if (typeof desktopMedia.addEventListener === "function") {
      desktopMedia.addEventListener("change", handleBreakpointChange);
    } else if (typeof desktopMedia.addListener === "function") {
      desktopMedia.addListener(handleBreakpointChange);
    }
  }

  function initCopyButtons() {
    const buttons = document.querySelectorAll("[data-copy-text], [data-copy-target]");
    buttons.forEach(function (btn) {
      const icon = btn.querySelector(".material-symbols-outlined");
      const labelEl = btn.querySelector("[data-copy-btn-label]");
      const originalText = labelEl ? labelEl.textContent : (!icon ? btn.textContent : null);

      btn.addEventListener("click", function () {
        let text = btn.getAttribute("data-copy-text") || "";
        if (!text) {
          const targetId = btn.getAttribute("data-copy-target");
          const targetEl = targetId ? document.getElementById(targetId) : null;
          if (targetEl) {
            text = (targetEl.textContent || "").trim();
          }
        }
        if (!text) return;

        const label = btn.getAttribute("data-copy-label") || "command";

        copyText(text)
          .then(function () {
            announce("Copied " + label + " to clipboard.");
            if (icon) {
              icon.textContent = "check";
              btn.classList.add("text-status-emerald");
            }
            if (labelEl) {
              labelEl.textContent = "Copied";
            } else if (!icon && originalText !== null) {
              btn.textContent = "Copied";
            }

            if (btn._copyResetTimer) {
              clearTimeout(btn._copyResetTimer);
            }
            btn._copyResetTimer = setTimeout(function () {
              if (icon) {
                icon.textContent = "content_copy";
                btn.classList.remove("text-status-emerald");
              }
              if (labelEl && originalText !== null) {
                labelEl.textContent = originalText;
              } else if (!icon && originalText !== null) {
                btn.textContent = originalText;
              }
            }, 1800);
          })
          .catch(function () {
            announce("Unable to copy " + label + " automatically.");
          });
      });
    });
  }

  function initComplianceFilter() {
    const filterButtons = document.querySelectorAll(".filter-btn");
    const inventoryRows = document.querySelectorAll("#inventory-body tr");
    if (!filterButtons.length || !inventoryRows.length) return;

    const inventoryStatus = document.getElementById("inventory-status");
    let inventoryStatusTimer = null;

    function announceInventoryStatus(message) {
      if (inventoryStatus) {
        if (inventoryStatusTimer) {
          clearTimeout(inventoryStatusTimer);
        }
        inventoryStatus.textContent = "";
        inventoryStatusTimer = setTimeout(function () {
          inventoryStatus.textContent = message;
        }, 20);
        return;
      }
      announce(message);
    }

    filterButtons.forEach(function (btn) {
      btn.addEventListener("click", function () {
        const filter = btn.getAttribute("data-filter");
        filterButtons.forEach(function (b) {
          b.setAttribute("aria-pressed", "false");
          b.classList.remove("bg-primary-container", "text-on-primary-fixed", "border-primary-container");
          b.classList.add("bg-sunken-chrome", "text-ink-secondary", "border-outline-control");
        });
        btn.setAttribute("aria-pressed", "true");
        btn.classList.remove("bg-sunken-chrome", "text-ink-secondary", "border-outline-control");
        btn.classList.add("bg-primary-container", "text-on-primary-fixed", "border-primary-container");

        let visibleCount = 0;
        inventoryRows.forEach(function (row) {
          const categories = (row.getAttribute("data-category") || "")
            .trim()
            .split(/\s+/)
            .filter(Boolean);
          const show = filter === "all" || categories.includes(filter);
          row.classList.toggle("hidden", !show);
          if (show) visibleCount += 1;
        });

        announceInventoryStatus(
          "Showing " + visibleCount + " of " + inventoryRows.length + " components for " + btn.textContent.trim() + "."
        );
      });
    });
  }

  function init() {
    ensureAnnouncer();
    initMobileNav();
    initCopyButtons();
    initComplianceFilter();
  }

  window.LumaSiteShell = {
    announce: announce,
    copyText: copyText
  };

  if (document.readyState === "loading") {
    document.addEventListener("DOMContentLoaded", init);
  } else {
    init();
  }
})();
