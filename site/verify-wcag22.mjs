#!/usr/bin/env node
/**
 * Automated WCAG 2.2 A/AA verification for LumaCinema public static site.
 * Serves site/public/ locally and verifies all 4 pages at 320x568, 390x844, and 1280x800.
 * See site/README.md for CDN vs. offline / enterprise audit expectations and self-hosting steps.
 */

import fs from "node:fs";
import http from "node:http";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { createRequire } from "node:module";
import { chromium } from "playwright-core";

const require = createRequire(import.meta.url);
const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const PUBLIC_DIR = path.join(__dirname, "public");

const PAGES = [
  {
    file: "index.html",
    expectedScrollRegions: 1,
    expectedCopyButtons: 1,
    expectedIconCopyButtons: 0,
    expectedMobileLinks: 6,
    activeNav: { label: "Overview", desktopHref: "#features", mobileHref: "#features", footerHref: "index.html" },
    anchors: ["main-content", "features", "architecture", "linux-matrix", "packages"],
  },
  {
    file: "downloads.html",
    expectedScrollRegions: 6,
    expectedCopyButtons: 6,
    expectedIconCopyButtons: 6,
    expectedMobileLinks: 4,
    activeNav: { label: "Downloads", desktopHref: "downloads.html", mobileHref: "downloads.html", footerHref: "downloads.html" },
    anchors: ["main-content"],
  },
  {
    file: "architecture.html",
    expectedScrollRegions: 2,
    expectedCopyButtons: 1,
    expectedIconCopyButtons: 0,
    expectedMobileLinks: 4,
    activeNav: { label: "Architecture", desktopHref: "architecture.html", mobileHref: "architecture.html", footerHref: "architecture.html" },
    anchors: ["main-content"],
  },
  {
    file: "compliance.html",
    expectedScrollRegions: 3,
    expectedCopyButtons: 2,
    expectedIconCopyButtons: 2,
    expectedMobileLinks: 4,
    activeNav: { label: "Compliance", desktopHref: "compliance.html", mobileHref: "compliance.html", footerHref: "compliance.html" },
    anchors: ["main-content", "inventory", "distributions", "abi-isolation"],
  },
];

const VIEWPORTS = [
  { name: "320x568", width: 320, height: 568, isMobile: true },
  { name: "390x844", width: 390, height: 844, isMobile: true },
  { name: "1280x800", width: 1280, height: 800, isMobile: false },
];

const MIME_TYPES = {
  ".html": "text/html; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".js": "application/javascript; charset=utf-8",
  ".png": "image/png",
  ".jpg": "image/jpeg",
  ".svg": "image/svg+xml",
  ".json": "application/json; charset=utf-8",
};

function parseArgs(argv) {
  let screenshotsDir = null;
  for (let i = 0; i < argv.length; i += 1) {
    if (argv[i] === "--screenshots" && argv[i + 1]) {
      screenshotsDir = path.resolve(argv[i + 1]);
      i += 1;
    }
  }
  return { screenshotsDir };
}

function resolveExecutablePath() {
  const candidates = [
    process.env.CHROME_PATH,
    "/usr/bin/google-chrome",
    "/usr/bin/chromium",
    "/usr/bin/chromium-browser",
  ].filter(Boolean);
  for (const candidate of candidates) {
    if (fs.existsSync(candidate)) {
      return candidate;
    }
  }
  return undefined;
}

function startStaticServer(rootDir) {
  return new Promise((resolve) => {
    const server = http.createServer((req, res) => {
      const urlPath = (req.url || "/").split("?")[0];
      const rel = urlPath === "/" ? "index.html" : urlPath.replace(/^\/+/, "");
      const filePath = path.resolve(rootDir, rel);
      if (!filePath.startsWith(rootDir) || !fs.existsSync(filePath) || fs.statSync(filePath).isDirectory()) {
        res.writeHead(404, { "Content-Type": "text/plain" });
        res.end("Not Found");
        return;
      }
      const ext = path.extname(filePath).toLowerCase();
      res.writeHead(200, { "Content-Type": MIME_TYPES[ext] || "application/octet-stream" });
      fs.createReadStream(filePath).pipe(res);
    });
    server.listen(0, "127.0.0.1", () => {
      const addr = server.address();
      resolve({ server, baseUrl: `http://127.0.0.1:${addr.port}` });
    });
  });
}

function assert(condition, failures, message) {
  if (!condition) {
    failures.push(message);
  }
}

const MATTE_SURFACE_TOKENS = [
  "--theater-backdrop",
  "--surface-container-lowest",
  "--canvas-background",
  "--sunken-chrome",
  "--input-background",
  "--raised-card",
  "--surface-container-low",
  "--surface-container",
  "--surface-container-high",
  "--surface-container-highest",
  "--surface-bright",
];

const FOREGROUND_AND_ACCENT_TOKENS = [
  "--ink-primary",
  "--ink-secondary",
  "--ink-tertiary",
  "--ink-muted",
  "--primary",
  "--primary-container",
  "--gold-accent",
  "--status-emerald",
  "--audio-emerald",
  "--spec-blue",
  "--hdr-gold",
  "--dolby-violet",
  "--error-red",
];

function parseHexToRgb(hex) {
  const cleaned = (hex || "").trim().replace(/^#/, "");
  if (!/^[0-9a-f]{6}$/i.test(cleaned)) {
    return null;
  }
  return {
    r: Number.parseInt(cleaned.slice(0, 2), 16) / 255,
    g: Number.parseInt(cleaned.slice(2, 4), 16) / 255,
    b: Number.parseInt(cleaned.slice(4, 6), 16) / 255,
  };
}

function relativeLuminance(rgb) {
  const linearize = (c) => (c <= 0.04045 ? c / 12.92 : ((c + 0.055) / 1.055) ** 2.4);
  return 0.2126 * linearize(rgb.r) + 0.7152 * linearize(rgb.g) + 0.0722 * linearize(rgb.b);
}

function contrastRatio(hexA, hexB) {
  const rgbA = parseHexToRgb(hexA);
  const rgbB = parseHexToRgb(hexB);
  if (!rgbA || !rgbB) {
    return 0;
  }
  const lA = relativeLuminance(rgbA);
  const lB = relativeLuminance(rgbB);
  const lighter = Math.max(lA, lB);
  const darker = Math.min(lA, lB);
  return (lighter + 0.05) / (darker + 0.05);
}

async function auditNonTextControlContrast(page, selector = "a, button") {
  return page.evaluate((sel) => {
    function parseRgba(str) {
      if (!str) return null;
      const match = str.match(/rgba?\(\s*([\d.]+)\s*,\s*([\d.]+)\s*,\s*([\d.]+)(?:\s*,\s*([\d.]+))?\s*\)/i);
      if (!match) return null;
      return {
        r: Number(match[1]),
        g: Number(match[2]),
        b: Number(match[3]),
        a: match[4] === undefined ? 1 : Number(match[4]),
      };
    }

    function compositeOver(fg, bg) {
      const a = fg.a;
      return {
        r: fg.r * a + bg.r * (1 - a),
        g: fg.g * a + bg.g * (1 - a),
        b: fg.b * a + bg.b * (1 - a),
        a: 1,
      };
    }

    function relativeLuminance(rgb) {
      const toLinear = (c) => {
        const s = c / 255;
        return s <= 0.04045 ? s / 12.92 : Math.pow((s + 0.055) / 1.055, 2.4);
      };
      return 0.2126 * toLinear(rgb.r) + 0.7152 * toLinear(rgb.g) + 0.0722 * toLinear(rgb.b);
    }

    function contrastRatio(c1, c2) {
      const l1 = relativeLuminance(c1);
      const l2 = relativeLuminance(c2);
      const lighter = Math.max(l1, l2);
      const darker = Math.min(l1, l2);
      return (lighter + 0.05) / (darker + 0.05);
    }

    function getEffectiveBackground(startEl) {
      const layers = [];
      let cur = startEl;
      while (cur && cur.nodeType === Node.ELEMENT_NODE) {
        const parsed = parseRgba(getComputedStyle(cur).backgroundColor);
        if (parsed && parsed.a > 0) {
          layers.push(parsed);
          if (parsed.a >= 0.999) break;
        }
        cur = cur.parentElement;
      }
      let color = { r: 9, g: 10, b: 12, a: 1 };
      for (let i = layers.length - 1; i >= 0; i -= 1) {
        color = compositeOver(layers[i], color);
      }
      return color;
    }

    function isVisibleElement(el) {
      const style = getComputedStyle(el);
      if (style.display === "none" || style.visibility === "hidden" || parseFloat(style.opacity) <= 0.01) {
        return false;
      }
      const rect = el.getBoundingClientRect();
      if (rect.width <= 0 || rect.height <= 0) {
        return false;
      }
      if (el.closest("[hidden]")) {
        return false;
      }
      return true;
    }

    const audited = [];
    const violations = [];

    document.querySelectorAll(sel).forEach((el) => {
      if (!isVisibleElement(el)) return;
      const style = getComputedStyle(el);
      const borderWidth = parseFloat(style.borderTopWidth || "0");
      const borderStyle = style.borderTopStyle;
      const borderParsed = parseRgba(style.borderTopColor);
      const hasVisibleBorder =
        borderWidth > 0 &&
        borderStyle &&
        borderStyle !== "none" &&
        borderStyle !== "hidden" &&
        borderParsed &&
        borderParsed.a > 0;

      if (!hasVisibleBorder) return;

      const parentBg = getEffectiveBackground(el.parentElement || document.documentElement);
      const elBg = getEffectiveBackground(el);
      const borderOverParent = compositeOver(borderParsed, parentBg);
      const borderOverBg = compositeOver(borderParsed, elBg);

      const borderToParent = Number(contrastRatio(borderOverParent, parentBg).toFixed(2));
      const borderToBackground = Number(contrastRatio(borderOverBg, elBg).toFixed(2));
      const backgroundToParent = Number(contrastRatio(elBg, parentBg).toFixed(2));

      const fillPasses = backgroundToParent >= 3.0;
      const borderPasses = borderToParent >= 3.0 && borderToBackground >= 3.0;

      const label = (el.getAttribute("aria-label") || el.textContent || el.id || el.tagName)
        .replace(/\s+/g, " ")
        .trim()
        .slice(0, 48);
      const record = {
        tag: el.tagName.toLowerCase(),
        id: el.id || "",
        label,
        borderColor: style.borderTopColor,
        borderToParent,
        borderToBackground,
        backgroundToParent,
        passed: fillPasses || borderPasses,
      };
      audited.push(record);
      if (!record.passed) {
        violations.push(record);
      }
    });

    return { auditedCount: audited.length, audited, violations };
  }, selector);
}

async function run() {
  const { screenshotsDir } = parseArgs(process.argv.slice(2));
  if (screenshotsDir) {
    fs.mkdirSync(screenshotsDir, { recursive: true });
  }

  const axeSource = fs.readFileSync(require.resolve("axe-core/axe.min.js"), "utf-8");
  const { server, baseUrl } = await startStaticServer(PUBLIC_DIR);
  const executablePath = resolveExecutablePath();

  const browser = await chromium.launch({
    headless: true,
    executablePath,
    args: ["--no-sandbox", "--disable-setuid-sandbox"],
  });

  const failures = [];
  let totalScrollRegions = 0;
  let totalCopyButtons = 0;
  let totalIconCopyButtons = 0;
  const globalScrollRegionLabels = new Set();
  const globalCopyButtonNames = new Set();

  try {
    const context = await browser.newContext({
      permissions: ["clipboard-read", "clipboard-write"],
    });
    const page = await context.newPage();

    for (const entry of PAGES) {
      const url = `${baseUrl}/${entry.file}`;
      const stem = entry.file.replace(/\.html$/, "");

      for (const vp of VIEWPORTS) {
        await page.setViewportSize({ width: vp.width, height: vp.height });
        await page.goto(url, { waitUntil: "networkidle" });
        await page.waitForTimeout(200);

        // 1. Zero horizontal overflow (closed menu)
        const overflowClosed = await page.evaluate(() => ({
          scrollWidth: document.documentElement.scrollWidth,
          innerWidth: window.innerWidth,
        }));
        assert(
          overflowClosed.scrollWidth <= overflowClosed.innerWidth,
          failures,
          `[${entry.file} @ ${vp.name}] Horizontal overflow (closed): scrollWidth=${overflowClosed.scrollWidth} > innerWidth=${overflowClosed.innerWidth}`
        );

        // 2. Run axe-core WCAG 2.2 A/AA audit
        await page.addScriptTag({ content: axeSource });
        const axeResults = await page.evaluate(async () => {
          return window.axe.run(document, {
            runOnly: {
              type: "tag",
              values: ["wcag2a", "wcag2aa", "wcag21a", "wcag21aa", "wcag22aa"],
            },
          });
        });
        if (axeResults.violations.length > 0) {
          for (const v of axeResults.violations) {
            const targets = v.nodes.map((n) => n.target.join(" ")).slice(0, 5).join("; ");
            failures.push(
              `[${entry.file} @ ${vp.name}] axe violation (${v.impact}) ${v.id}: ${v.help} -> ${targets}`
            );
          }
        }

        // 2b. WCAG 2.2 SC 1.4.11 Non-text Contrast (>= 3.0:1 for visible bordered interactive controls)
        const nonTextAudit = await auditNonTextControlContrast(page);
        assert(
          nonTextAudit.auditedCount >= 1,
          failures,
          `[${entry.file} @ ${vp.name}] Expected at least 1 visible bordered interactive control to audit for SC 1.4.11`
        );
        for (const v of nonTextAudit.violations) {
          failures.push(
            `[${entry.file} @ ${vp.name}] SC 1.4.11 non-text contrast failure on <${v.tag}${v.id ? "#" + v.id : ""}> "${v.label}" (border=${v.borderColor}, borderToParent=${v.borderToParent}:1, borderToBg=${v.borderToBackground}:1, bgToParent=${v.backgroundToParent}:1; requires >= 3.0:1)`
          );
        }

        // 3. Zero backdrop-blur glass effects
        const blurIssues = await page.evaluate(() => {
          const hits = [];
          document.querySelectorAll("*").forEach((el) => {
            const cls = typeof el.className === "string" ? el.className : "";
            if (cls.includes("backdrop-blur")) {
              hits.push(`class:${el.tagName}.${cls}`);
            }
            const style = getComputedStyle(el);
            if (style.backdropFilter && style.backdropFilter !== "none") {
              hits.push(`css:${el.tagName}:${style.backdropFilter}`);
            }
          });
          return hits;
        });
        assert(
          blurIssues.length === 0,
          failures,
          `[${entry.file} @ ${vp.name}] Found disallowed backdrop-blur effects: ${blurIssues.join(", ")}`
        );

        // 4. Mobile vs Desktop navigation checks
        const toggle = page.locator("#mobile-nav-toggle");
        const panel = page.locator("#mobile-nav-panel");

        if (vp.isMobile) {
          assert(await toggle.isVisible(), failures, `[${entry.file} @ ${vp.name}] Mobile toggle button is not visible`);
          assert(
            (await toggle.getAttribute("aria-expanded")) === "false",
            failures,
            `[${entry.file} @ ${vp.name}] Mobile toggle aria-expanded should start false`
          );
          assert(
            (await toggle.getAttribute("aria-controls")) === "mobile-nav-panel",
            failures,
            `[${entry.file} @ ${vp.name}] Mobile toggle aria-controls should be mobile-nav-panel`
          );
          const toggleBox = await toggle.boundingBox();
          assert(
            toggleBox && toggleBox.width >= 44 && toggleBox.height >= 44,
            failures,
            `[${entry.file} @ ${vp.name}] Mobile toggle target size too small: ${JSON.stringify(toggleBox)}`
          );

          // Open mobile menu
          await toggle.click();
          assert(await panel.isVisible(), failures, `[${entry.file} @ ${vp.name}] Mobile nav panel did not open`);
          assert(
            (await toggle.getAttribute("aria-expanded")) === "true",
            failures,
            `[${entry.file} @ ${vp.name}] Mobile toggle aria-expanded did not become true`
          );

          // Mobile nav scroll cap (viewport-bounded max-height + overflow-y: auto)
          const mobileNavScrollCap = await panel.evaluate((el) => {
            const style = getComputedStyle(el);
            return {
              hasMaxHClass: el.classList.contains("max-h-[calc(100vh-5.5rem)]"),
              hasOverflowClass: el.classList.contains("overflow-y-auto"),
              maxHeight: style.maxHeight,
              maxHeightPx: Number.parseFloat(style.maxHeight || "0"),
              overflowY: style.overflowY,
              innerHeight: window.innerHeight,
            };
          });
          assert(
            mobileNavScrollCap.hasMaxHClass &&
              mobileNavScrollCap.hasOverflowClass &&
              mobileNavScrollCap.overflowY === "auto" &&
              mobileNavScrollCap.maxHeight !== "none" &&
              mobileNavScrollCap.maxHeightPx > 0 &&
              mobileNavScrollCap.maxHeightPx <= mobileNavScrollCap.innerHeight,
            failures,
            `[${entry.file} @ ${vp.name}] Mobile nav panel missing viewport scroll cap: ${JSON.stringify(mobileNavScrollCap)}`
          );

          // Zero horizontal overflow while open
          const overflowOpen = await page.evaluate(() => ({
            scrollWidth: document.documentElement.scrollWidth,
            innerWidth: window.innerWidth,
          }));
          assert(
            overflowOpen.scrollWidth <= overflowOpen.innerWidth,
            failures,
            `[${entry.file} @ ${vp.name}] Horizontal overflow (menu open): scrollWidth=${overflowOpen.scrollWidth} > innerWidth=${overflowOpen.innerWidth}`
          );

          // Mobile links count, aria-current, and >= 44x44 targets
          const mobileLinks = panel.locator("a");
          const mobileLinkCount = await mobileLinks.count();
          assert(
            mobileLinkCount === entry.expectedMobileLinks,
            failures,
            `[${entry.file} @ ${vp.name}] Expected ${entry.expectedMobileLinks} mobile nav links, got ${mobileLinkCount}`
          );
          const mobileCurrentLinks = panel.locator('a[aria-current="page"]');
          const mobileCurrentCount = await mobileCurrentLinks.count();
          assert(
            mobileCurrentCount === 1,
            failures,
            `[${entry.file} @ ${vp.name}] Expected 1 aria-current="page" in mobile panel, got ${mobileCurrentCount}`
          );
          if (mobileCurrentCount === 1) {
            const mobileCurrentHref = await mobileCurrentLinks.first().getAttribute("href");
            const mobileCurrentText = (await mobileCurrentLinks.first().textContent())?.trim();
            assert(
              mobileCurrentHref === entry.activeNav.mobileHref && mobileCurrentText === entry.activeNav.label,
              failures,
              `[${entry.file} @ ${vp.name}] Mobile aria-current="page" mismatch: got "${mobileCurrentText}" (${mobileCurrentHref}), expected "${entry.activeNav.label}" (${entry.activeNav.mobileHref})`
            );
          }
          for (let i = 0; i < mobileLinkCount; i += 1) {
            const box = await mobileLinks.nth(i).boundingBox();
            assert(
              box && box.width >= 44 && box.height >= 44,
              failures,
              `[${entry.file} @ ${vp.name}] Mobile nav link #${i} target size < 44x44: ${JSON.stringify(box)}`
            );
          }

          if (screenshotsDir && vp.name === "390x844") {
            await page.screenshot({ path: path.join(screenshotsDir, `${stem}-mobile-open.png`) });
          }

          // Escape closes menu and returns focus to toggle button
          await page.keyboard.press("Escape");
          assert(await panel.isHidden(), failures, `[${entry.file} @ ${vp.name}] Escape did not close mobile panel`);
          assert(
            (await toggle.getAttribute("aria-expanded")) === "false",
            failures,
            `[${entry.file} @ ${vp.name}] Escape did not reset aria-expanded to false`
          );
          const focusedId = await page.evaluate(() => document.activeElement?.id || "");
          assert(
            focusedId === "mobile-nav-toggle",
            failures,
            `[${entry.file} @ ${vp.name}] Escape did not return focus to #mobile-nav-toggle (got #${focusedId})`
          );

          // On index.html, selecting an in-page anchor closes the panel
          if (entry.file === "index.html") {
            await toggle.click();
            await panel.locator('a[href="#linux-matrix"]').click();
            assert(
              await panel.isHidden(),
              failures,
              `[${entry.file} @ ${vp.name}] Clicking in-page anchor did not close mobile nav panel`
            );
          }
        } else {
          // Desktop 1280x800 checks
          assert(await toggle.isHidden(), failures, `[${entry.file} @ ${vp.name}] Mobile toggle should be hidden at 1280px`);
          const desktopCurrentLinks = page.locator(
            'header nav[aria-label="Primary Navigation"] .hidden.md\\:flex a[aria-current="page"]'
          );
          const desktopCurrent = await desktopCurrentLinks.count();
          assert(
            desktopCurrent === 1,
            failures,
            `[${entry.file} @ ${vp.name}] Expected 1 desktop nav link with aria-current="page", got ${desktopCurrent}`
          );
          if (desktopCurrent === 1) {
            const desktopCurrentHref = await desktopCurrentLinks.first().getAttribute("href");
            const desktopCurrentText = (await desktopCurrentLinks.first().textContent())?.trim();
            assert(
              desktopCurrentHref === entry.activeNav.desktopHref && desktopCurrentText === entry.activeNav.label,
              failures,
              `[${entry.file} @ ${vp.name}] Desktop aria-current="page" mismatch: got "${desktopCurrentText}" (${desktopCurrentHref}), expected "${entry.activeNav.label}" (${entry.activeNav.desktopHref})`
            );
          }

          if (screenshotsDir) {
            await page.screenshot({ path: path.join(screenshotsDir, `${stem}-desktop.png`) });
          }
        }

        // Capture 320px closed screenshot for visual reflow verification
        if (screenshotsDir && vp.name === "320x568") {
          await page.screenshot({ path: path.join(screenshotsDir, `${stem}-320px.png`) });
        }

        // Verify zero clipped truncate command blocks (code.truncate / pre.truncate with scrollWidth > clientWidth)
        const clippedTruncateBlocks = await page.evaluate(() => {
          return Array.from(document.querySelectorAll("code.truncate, pre.truncate"))
            .filter((el) => el.scrollWidth > el.clientWidth)
            .map((el) => ({
              tag: el.tagName,
              text: (el.textContent || "").trim().slice(0, 80),
              scrollWidth: el.scrollWidth,
              clientWidth: el.clientWidth,
            }));
        });
        assert(
          clippedTruncateBlocks.length === 0,
          failures,
          `[${entry.file} @ ${vp.name}] Clipped truncate command block(s) detected: ${JSON.stringify(clippedTruncateBlocks)}`
        );

        // Verify keyboard ArrowRight/ArrowLeft scrolling & :focus-visible on overflowing scroll regions at 390x844
        if (vp.name === "390x844") {
          const scrollLocators = page.locator(".overflow-x-auto");
          const scrollCount = await scrollLocators.count();
          let overflowingTested = 0;
          for (let i = 0; i < scrollCount; i += 1) {
            const region = scrollLocators.nth(i);
            const metrics = await region.evaluate((el) => ({
              scrollWidth: el.scrollWidth,
              clientWidth: el.clientWidth,
              ariaLabel: el.getAttribute("aria-label") || "",
            }));
            if (metrics.scrollWidth > metrics.clientWidth + 1) {
              overflowingTested += 1;
              await region.scrollIntoViewIfNeeded();
              await page.keyboard.press("Shift");
              await region.evaluate((el) => {
                el.scrollLeft = 0;
                el.focus();
              });
              const focusInfo = await region.evaluate((el) => {
                const style = getComputedStyle(el);
                return {
                  isFocused: document.activeElement === el,
                  matchesFocusVisible: el.matches(":focus-visible"),
                  outlineStyle: style.outlineStyle,
                  outlineWidth: parseFloat(style.outlineWidth || "0"),
                };
              });
              assert(
                focusInfo.isFocused &&
                  focusInfo.matchesFocusVisible &&
                  focusInfo.outlineStyle !== "none" &&
                  focusInfo.outlineWidth >= 2,
                failures,
                `[${entry.file} @ ${vp.name}] Overflowing scroll region "${metrics.ariaLabel}" missing visible :focus-visible ring: ${JSON.stringify(focusInfo)}`
              );

              await page.keyboard.press("ArrowRight");
              await page.keyboard.press("ArrowRight");
              await page.waitForTimeout(250);
              const afterRight = await region.evaluate((el) => el.scrollLeft);
              assert(
                afterRight > 0,
                failures,
                `[${entry.file} @ ${vp.name}] Scroll region "${metrics.ariaLabel}" did not scroll horizontally on ArrowRight (scrollLeft=${afterRight}, scrollWidth=${metrics.scrollWidth}, clientWidth=${metrics.clientWidth})`
              );

              await page.keyboard.press("ArrowLeft");
              await page.keyboard.press("ArrowLeft");
              await page.keyboard.press("ArrowLeft");
              await page.waitForTimeout(250);
              const afterLeft = await region.evaluate((el) => el.scrollLeft);
              assert(
                afterLeft < afterRight,
                failures,
                `[${entry.file} @ ${vp.name}] Scroll region "${metrics.ariaLabel}" did not scroll back on ArrowLeft (afterLeft=${afterLeft}, afterRight=${afterRight})`
              );
            }
          }
          assert(
            overflowingTested >= 1,
            failures,
            `[${entry.file} @ ${vp.name}] Expected at least 1 overflowing scroll region to verify ArrowRight keyboard scrolling`
          );
        }

        // 4b. WCAG 2.2 SC 2.4.11 Focus Not Obscured (Minimum) — scroll-padding-top token & reverse Tab (Shift+Tab)
        const scrollPaddingAudit = await page.evaluate(() => {
          const rootStyle = getComputedStyle(document.documentElement);
          const header = document.querySelector("header");
          return {
            token: rootStyle.getPropertyValue("--sticky-header-offset").trim(),
            scrollPaddingTop: parseFloat(rootStyle.scrollPaddingTop || "0"),
            headerBottom: header ? header.getBoundingClientRect().bottom : 0,
          };
        });
        assert(
          Boolean(scrollPaddingAudit.token),
          failures,
          `[${entry.file} @ ${vp.name}] Missing :root --sticky-header-offset CSS custom property`
        );
        assert(
          scrollPaddingAudit.scrollPaddingTop >= scrollPaddingAudit.headerBottom,
          failures,
          `[${entry.file} @ ${vp.name}] html scroll-padding-top (${scrollPaddingAudit.scrollPaddingTop}px) < sticky header bottom (${scrollPaddingAudit.headerBottom}px)`
        );

        const reverseFocusReady = await page.evaluate(() => {
          window.scrollTo({ top: document.documentElement.scrollHeight, behavior: "instant" });
          const footerControls = Array.from(
            document.querySelectorAll("footer a[href], footer button:not([disabled]), footer [tabindex='0']")
          );
          const lastFooterControl = footerControls[footerControls.length - 1];
          if (!lastFooterControl) {
            return false;
          }
          window.__sc2411Visited = new Set([lastFooterControl]);
          lastFooterControl.focus({ preventScroll: true });
          return document.activeElement === lastFooterControl;
        });
        assert(
          reverseFocusReady,
          failures,
          `[${entry.file} @ ${vp.name}] Could not initialize reverse Tab focus from footer`
        );

        if (reverseFocusReady) {
          let checkedControls = 0;
          for (let step = 0; step < 200; step += 1) {
            await page.keyboard.press("Shift+Tab");
            await page.evaluate(
              () =>
                new Promise((resolve) => {
                  let prevY = window.scrollY;
                  let stableFrames = 0;
                  let frames = 0;
                  const waitUntilSettled = () => {
                    frames += 1;
                    const curY = window.scrollY;
                    if (Math.abs(curY - prevY) < 0.5) {
                      stableFrames += 1;
                    } else {
                      stableFrames = 0;
                      prevY = curY;
                    }
                    if (stableFrames >= 4 || frames >= 150) {
                      resolve();
                    } else {
                      requestAnimationFrame(waitUntilSettled);
                    }
                  };
                  requestAnimationFrame(waitUntilSettled);
                })
            );

            const focusMetrics = await page.evaluate(() => {
              const active = document.activeElement;
              const header = document.querySelector("header");
              if (!active || active === document.body || active === document.documentElement || !header) {
                return { done: true };
              }
              if (header.contains(active) || active.classList.contains("skip-link")) {
                return { done: true };
              }
              if (window.__sc2411Visited && window.__sc2411Visited.has(active)) {
                return { done: true };
              }
              window.__sc2411Visited?.add(active);

              const rect = active.getBoundingClientRect();
              const headerRect = header.getBoundingClientRect();
              const viewportHeight = window.innerHeight;
              const availableHeight = viewportHeight - headerRect.bottom;
              const visibleTop = Math.max(rect.top, headerRect.bottom);
              const visibleBottom = Math.min(rect.bottom, viewportHeight);
              const visibleHeight = Math.max(0, visibleBottom - visibleTop);
              const label = (
                active.getAttribute("aria-label") ||
                active.id ||
                active.textContent ||
                ""
              )
                .replace(/\s+/g, " ")
                .trim()
                .slice(0, 60);

              return {
                done: false,
                tag: active.tagName,
                id: active.id || "",
                label,
                top: Math.round(rect.top * 10) / 10,
                bottom: Math.round(rect.bottom * 10) / 10,
                height: Math.round(rect.height * 10) / 10,
                headerBottom: Math.round(headerRect.bottom * 10) / 10,
                availableHeight: Math.round(availableHeight * 10) / 10,
                visibleHeight: Math.round(visibleHeight * 10) / 10,
              };
            });

            if (focusMetrics.done) {
              break;
            }
            checkedControls += 1;
            const descriptor = `${focusMetrics.tag}${focusMetrics.id ? `#${focusMetrics.id}` : ""} ("${focusMetrics.label}")`;
            assert(
              focusMetrics.visibleHeight > 0 && focusMetrics.bottom > focusMetrics.headerBottom,
              failures,
              `[${entry.file} @ ${vp.name}] SC 2.4.11 focus fully obscured by sticky header on Shift+Tab: ${descriptor} bottom=${focusMetrics.bottom}px <= headerBottom=${focusMetrics.headerBottom}px`
            );
            if (focusMetrics.height <= focusMetrics.availableHeight) {
              assert(
                focusMetrics.top >= focusMetrics.headerBottom - 1,
                failures,
                `[${entry.file} @ ${vp.name}] SC 2.4.11 focus overlaps sticky header on Shift+Tab: ${descriptor} top=${focusMetrics.top}px < headerBottom=${focusMetrics.headerBottom}px`
              );
            }
          }

          await page.evaluate(() => {
            delete window.__sc2411Visited;
          });
          assert(
            checkedControls >= 1,
            failures,
            `[${entry.file} @ ${vp.name}] Reverse Tab SC 2.4.11 check visited 0 controls outside header`
          );
        }
      }

      // Per-page structural & interactive checks (run once at 1280x800)
      await page.setViewportSize({ width: 1280, height: 800 });
      await page.goto(url, { waitUntil: "networkidle" });

      // 4b. Verify outline-control & outline-variant tokens and decorative border preservation
      const tokenCheck = await page.evaluate(() => {
        const rootStyle = getComputedStyle(document.documentElement);
        const topbar = document.querySelector(".bento-topbar");
        const decorativeTile = document.querySelector('.bento-tile:not(a):not(button):not([class*="border-"])');
        return {
          outlineControl: rootStyle.getPropertyValue("--outline-control").trim().toLowerCase(),
          outlineVariant: rootStyle.getPropertyValue("--outline-variant").trim().toLowerCase(),
          topbarBorder: topbar ? getComputedStyle(topbar).borderTopColor : null,
          decorativeTileBorder: decorativeTile ? getComputedStyle(decorativeTile).borderTopColor : null,
        };
      });
      assert(
        tokenCheck.outlineControl === "#827868" && tokenCheck.outlineVariant === "#4e453a",
        failures,
        `[${entry.file}] Unexpected outline tokens: ${JSON.stringify(tokenCheck)}`
      );
      assert(
        tokenCheck.topbarBorder === "rgb(78, 69, 58)",
        failures,
        `[${entry.file}] .bento-topbar should retain #4e453a (rgb(78, 69, 58)), got ${tokenCheck.topbarBorder}`
      );
      if (tokenCheck.decorativeTileBorder !== null) {
        assert(
          tokenCheck.decorativeTileBorder === "rgb(78, 69, 58)",
          failures,
          `[${entry.file}] Decorative .bento-tile should retain #4e453a (rgb(78, 69, 58)), got ${tokenCheck.decorativeTileBorder}`
        );
      }

      // 4c. Token contrast (>= 4.5:1 across all matte surfaces) & zero border-white/10 regressions
      const tokenSnapshot = await page.evaluate(
        ({ surfaces, foregrounds }) => {
          const rootStyle = getComputedStyle(document.documentElement);
          const read = (names) =>
            Object.fromEntries(names.map((n) => [n, rootStyle.getPropertyValue(n).trim()]));
          const borderWhiteHits = Array.from(document.querySelectorAll("*"))
            .filter((el) => el.classList && el.classList.contains("border-white/10"))
            .map((el) => `${el.tagName.toLowerCase()}${el.id ? "#" + el.id : ""}`);
          return {
            surfaces: read(surfaces),
            foregrounds: read(foregrounds),
            borderWhiteHits,
          };
        },
        { surfaces: MATTE_SURFACE_TOKENS, foregrounds: FOREGROUND_AND_ACCENT_TOKENS }
      );
      assert(
        tokenSnapshot.borderWhiteHits.length === 0,
        failures,
        `[${entry.file}] Found disallowed border-white/10 elements: ${tokenSnapshot.borderWhiteHits.join(", ")}`
      );
      for (const [fgName, fgHex] of Object.entries(tokenSnapshot.foregrounds)) {
        for (const [bgName, bgHex] of Object.entries(tokenSnapshot.surfaces)) {
          const ratio = contrastRatio(fgHex, bgHex);
          assert(
            ratio >= 4.5,
            failures,
            `[${entry.file}] Token contrast ${fgName} (${fgHex}) on ${bgName} (${bgHex}) is ${ratio.toFixed(2)}:1 (< 4.5:1)`
          );
        }
      }

      // 5. Skip link first-Tab visibility, Enter focus transfer to #main-content & next Tab into main
      const skipLink = page.locator('a.skip-link[href="#main-content"]');
      assert((await skipLink.count()) === 1, failures, `[${entry.file}] Missing skip link to #main-content`);
      assert(
        (await page.locator('main#main-content[tabindex="-1"]').count()) === 1,
        failures,
        `[${entry.file}] Missing <main id="main-content" tabindex="-1">`
      );
      const skipHiddenAtRest = await skipLink.evaluate((el) => {
        const style = getComputedStyle(el);
        return parseFloat(style.opacity) === 0 && style.position === "fixed";
      });
      assert(skipHiddenAtRest, failures, `[${entry.file}] Skip link should be fixed and visually hidden at rest`);

      await page.keyboard.press("Tab");
      const firstTabCheck = await page.evaluate(() => {
        const active = document.activeElement;
        const header = document.querySelector("header");
        if (!active || !active.matches('a.skip-link[href="#main-content"]')) {
          return { ok: false, reason: `first Tab focused ${active?.tagName}#${active?.id}.${active?.className}` };
        }
        const skipStyle = getComputedStyle(active);
        const headerStyle = header ? getComputedStyle(header) : null;
        const rect = active.getBoundingClientRect();
        const skipZ = Number.parseInt(skipStyle.zIndex || "0", 10);
        const headerZ = Number.parseInt(headerStyle?.zIndex || "0", 10);
        return {
          ok: parseFloat(skipStyle.opacity) > 0.9 && rect.top >= 0 && rect.bottom > 0 && skipZ > headerZ,
          reason: `opacity=${skipStyle.opacity}, top=${rect.top}, zIndex=${skipZ} vs header=${headerZ}`,
        };
      });
      assert(firstTabCheck.ok, failures, `[${entry.file}] Skip link first-Tab visibility check failed: ${firstTabCheck.reason}`);

      if (screenshotsDir && entry.file === "index.html") {
        await page.screenshot({ path: path.join(screenshotsDir, "index-skip-link-focused.png") });
      }

      await page.keyboard.press("Enter");
      await page.waitForTimeout(100);
      const afterSkipActiveId = await page.evaluate(() => document.activeElement?.id || "");
      assert(
        afterSkipActiveId === "main-content",
        failures,
        `[${entry.file}] Activating skip link did not move focus to #main-content (got #${afterSkipActiveId})`
      );

      await page.keyboard.press("Tab");
      const nextFocusInMain = await page.evaluate(() => {
        const main = document.getElementById("main-content");
        const active = document.activeElement;
        return Boolean(main && active && active !== main && main.contains(active));
      });
      assert(
        nextFocusInMain,
        failures,
        `[${entry.file}] Tab after skip-link activation did not move focus to an interactive element inside #main-content`
      );

      // 5b. Anchor scroll-offset clears sticky header (y >= headerBottom)
      for (const anchorId of entry.anchors) {
        const scrollCheck = await page.evaluate((id) => {
          const el = document.getElementById(id);
          const header = document.querySelector("header");
          if (!el || !header) {
            return { found: false, scrollMarginTop: 0, headerBottom: 0 };
          }
          const scrollMarginTop = parseFloat(getComputedStyle(el).scrollMarginTop || "0");
          const headerBottom = header.getBoundingClientRect().bottom;
          // Jump to anchor with instant scroll to verify browser scroll-margin-top clearance deterministically
          el.scrollIntoView({ behavior: "instant", block: "start" });
          const targetTop = el.getBoundingClientRect().top;
          const updatedHeaderBottom = header.getBoundingClientRect().bottom;
          return {
            found: true,
            scrollMarginTop,
            targetTop,
            headerBottom: updatedHeaderBottom,
          };
        }, anchorId);
        assert(scrollCheck.found, failures, `[${entry.file}] Missing expected anchor #${anchorId}`);
        assert(
          scrollCheck.scrollMarginTop >= scrollCheck.headerBottom,
          failures,
          `[${entry.file}] #${anchorId} scroll-margin-top (${scrollCheck.scrollMarginTop}px) < header bottom (${scrollCheck.headerBottom}px)`
        );
        assert(
          scrollCheck.targetTop >= scrollCheck.headerBottom - 1,
          failures,
          `[${entry.file}] #${anchorId} overlaps sticky header after jump: top=${scrollCheck.targetTop}px < headerBottom=${scrollCheck.headerBottom}px`
        );
      }
      await page.evaluate(() => window.scrollTo({ top: 0, behavior: "instant" }));

      // 6. Footer Navigation landmark with all 4 internal links & matching aria-current="page"
      const footerNav = page.locator('footer nav[aria-label="Footer Navigation"]');
      assert((await footerNav.count()) === 1, failures, `[${entry.file}] Missing <nav aria-label="Footer Navigation">`);
      for (const href of ["index.html", "downloads.html", "architecture.html", "compliance.html"]) {
        assert(
          (await footerNav.locator(`a[href="${href}"]`).count()) >= 1,
          failures,
          `[${entry.file}] Footer Navigation missing link to ${href}`
        );
      }
      const footerCurrentLinks = footerNav.locator('a[aria-current="page"]');
      const footerCurrentCount = await footerCurrentLinks.count();
      assert(
        footerCurrentCount === 1,
        failures,
        `[${entry.file}] Expected 1 footer nav link with aria-current="page", got ${footerCurrentCount}`
      );
      if (footerCurrentCount === 1) {
        const footerCurrentHref = await footerCurrentLinks.first().getAttribute("href");
        const footerCurrentText = (await footerCurrentLinks.first().textContent())?.trim();
        assert(
          footerCurrentHref === entry.activeNav.footerHref && footerCurrentText === entry.activeNav.label,
          failures,
          `[${entry.file}] Footer aria-current="page" mismatch: got "${footerCurrentText}" (${footerCurrentHref}), expected "${entry.activeNav.label}" (${entry.activeNav.footerHref})`
        );
      }

      // 7. All overflow-x-auto containers focusable with role="region", unique aria-label, logical Tab order & :focus-visible
      const scrollRegions = await page.evaluate(() => {
        const els = Array.from(document.querySelectorAll(".overflow-x-auto"));
        return els.map((el) => {
          const siblingCopyBtn = el.parentElement
            ? el.parentElement.querySelector(":scope > button[data-copy-text], :scope > button[data-copy-target]")
            : null;
          const precedesCopyBtn = siblingCopyBtn
            ? Boolean(el.compareDocumentPosition(siblingCopyBtn) & Node.DOCUMENT_POSITION_FOLLOWING)
            : true;
          return {
            tag: el.tagName,
            tabindex: el.getAttribute("tabindex"),
            role: el.getAttribute("role"),
            ariaLabel: (el.getAttribute("aria-label") || "").trim(),
            precedesCopyBtn,
          };
        });
      });
      totalScrollRegions += scrollRegions.length;
      assert(
        scrollRegions.length === entry.expectedScrollRegions,
        failures,
        `[${entry.file}] Expected ${entry.expectedScrollRegions} overflow-x-auto containers, got ${scrollRegions.length}`
      );
      const pageScrollLabels = new Set();
      for (let idx = 0; idx < scrollRegions.length; idx += 1) {
        const r = scrollRegions[idx];
        assert(
          r.tabindex === "0" && r.role === "region" && Boolean(r.ariaLabel),
          failures,
          `[${entry.file}] overflow-x-auto #${idx} missing tabindex/role/aria-label: ${JSON.stringify(r)}`
        );
        assert(
          !pageScrollLabels.has(r.ariaLabel) && !globalScrollRegionLabels.has(r.ariaLabel),
          failures,
          `[${entry.file}] Duplicate scroll region aria-label: "${r.ariaLabel}"`
        );
        pageScrollLabels.add(r.ariaLabel);
        globalScrollRegionLabels.add(r.ariaLabel);
        assert(
          r.precedesCopyBtn,
          failures,
          `[${entry.file}] Scroll region "${r.ariaLabel}" does not precede its companion copy button in Tab order`
        );

        const regionLocator = page.locator(".overflow-x-auto").nth(idx);
        await page.keyboard.press("Shift");
        await regionLocator.evaluate((el) => el.focus());
        const regionFocus = await regionLocator.evaluate((el) => {
          const style = getComputedStyle(el);
          return {
            isFocused: document.activeElement === el,
            matchesFocusVisible: el.matches(":focus-visible"),
            outlineStyle: style.outlineStyle,
            outlineWidth: parseFloat(style.outlineWidth || "0"),
          };
        });
        assert(
          regionFocus.isFocused &&
            regionFocus.matchesFocusVisible &&
            regionFocus.outlineStyle !== "none" &&
            regionFocus.outlineWidth >= 2,
          failures,
          `[${entry.file}] Scroll region "${r.ariaLabel}" missing visible :focus-visible ring: ${JSON.stringify(regionFocus)}`
        );
      }

      // 8. All Material Symbols spans carry aria-hidden="true"
      const exposedIcons = await page.evaluate(() => {
        return Array.from(document.querySelectorAll(".material-symbols-outlined"))
          .filter((el) => el.getAttribute("aria-hidden") !== "true")
          .map((el) => el.textContent?.trim());
      });
      assert(
        exposedIcons.length === 0,
        failures,
        `[${entry.file}] Material Symbols spans missing aria-hidden="true": ${exposedIcons.join(", ")}`
      );

      // 9. All 14 copy buttons >= 44x44 CSS px, non-overlapping flex layout, unique clean ARIA names & :focus-visible
      const allCopyButtons = page.locator("button[data-copy-text], button[data-copy-target]");
      const copyBtnCount = await allCopyButtons.count();
      totalCopyButtons += copyBtnCount;
      assert(
        copyBtnCount === entry.expectedCopyButtons,
        failures,
        `[${entry.file}] Expected ${entry.expectedCopyButtons} total copy buttons, got ${copyBtnCount}`
      );
      const iconCopyButtons = page.locator("button[data-copy-text]");
      const iconCopyCount = await iconCopyButtons.count();
      totalIconCopyButtons += iconCopyCount;
      assert(
        iconCopyCount === entry.expectedIconCopyButtons,
        failures,
        `[${entry.file}] Expected ${entry.expectedIconCopyButtons} icon-only copy buttons, got ${iconCopyCount}`
      );

      const pageCopyNames = new Set();
      for (let i = 0; i < copyBtnCount; i += 1) {
        const btn = allCopyButtons.nth(i);
        const box = await btn.boundingBox();
        assert(
          box && box.width >= 44 && box.height >= 44,
          failures,
          `[${entry.file}] Copy button #${i} smaller than 44x44: ${JSON.stringify(box)}`
        );

        const copyAudit = await btn.evaluate((el) => {
          const style = getComputedStyle(el);
          const ariaLabel = (el.getAttribute("aria-label") || "").trim();
          // Compute accessible name excluding aria-hidden descendants
          let visibleText = "";
          const walker = document.createTreeWalker(el, NodeFilter.SHOW_TEXT);
          let node = walker.nextNode();
          while (node) {
            const parentEl = node.parentElement;
            if (!parentEl || !parentEl.closest('[aria-hidden="true"]')) {
              visibleText += node.textContent || "";
            }
            node = walker.nextNode();
          }
          const accessibleName = (ariaLabel || visibleText).replace(/\s+/g, " ").trim();
          const unhiddenIcons = Array.from(el.querySelectorAll(".material-symbols-outlined")).filter(
            (ic) => ic.getAttribute("aria-hidden") !== "true"
          ).length;

          // Check non-overlap with sibling <pre> or <code> in the same parent container
          const siblingCode = el.parentElement
            ? el.parentElement.querySelector("pre, code")
            : null;
          let overlapsCode = false;
          let overlapDetail = null;
          if (siblingCode && siblingCode !== el) {
            const bRect = el.getBoundingClientRect();
            const cRect = siblingCode.getBoundingClientRect();
            const xOverlap = bRect.left < cRect.right - 0.5 && bRect.right > cRect.left + 0.5;
            const yOverlap = bRect.top < cRect.bottom - 0.5 && bRect.bottom > cRect.top + 0.5;
            overlapsCode = xOverlap && yOverlap;
            if (overlapsCode) {
              overlapDetail = { btn: bRect.toJSON(), code: cRect.toJSON() };
            }
          }

          return {
            position: style.position,
            accessibleName,
            unhiddenIcons,
            overlapsCode,
            overlapDetail,
          };
        });

        assert(
          copyAudit.position !== "absolute",
          failures,
          `[${entry.file}] Copy button #${i} ("${copyAudit.accessibleName}") uses disallowed position: absolute`
        );
        assert(
          !copyAudit.overlapsCode,
          failures,
          `[${entry.file}] Copy button #${i} ("${copyAudit.accessibleName}") overlaps sibling code/pre: ${JSON.stringify(copyAudit.overlapDetail)}`
        );
        assert(
          copyAudit.unhiddenIcons === 0,
          failures,
          `[${entry.file}] Copy button #${i} ("${copyAudit.accessibleName}") has unhidden Material Symbols icon`
        );
        assert(
          Boolean(copyAudit.accessibleName) &&
            !/content_copy/i.test(copyAudit.accessibleName) &&
            !/^check$/i.test(copyAudit.accessibleName),
          failures,
          `[${entry.file}] Copy button #${i} has invalid or ligature-leaking accessible name: "${copyAudit.accessibleName}"`
        );
        assert(
          !pageCopyNames.has(copyAudit.accessibleName) && !globalCopyButtonNames.has(copyAudit.accessibleName),
          failures,
          `[${entry.file}] Duplicate copy button accessible name: "${copyAudit.accessibleName}"`
        );
        pageCopyNames.add(copyAudit.accessibleName);
        globalCopyButtonNames.add(copyAudit.accessibleName);

        // Verify :focus-visible ring on copy button
        await page.keyboard.press("Shift");
        await btn.evaluate((el) => el.focus());
        const btnFocus = await btn.evaluate((el) => {
          const style = getComputedStyle(el);
          return {
            isFocused: document.activeElement === el,
            matchesFocusVisible: el.matches(":focus-visible"),
            outlineStyle: style.outlineStyle,
            outlineWidth: parseFloat(style.outlineWidth || "0"),
          };
        });
        assert(
          btnFocus.isFocused &&
            btnFocus.matchesFocusVisible &&
            btnFocus.outlineStyle !== "none" &&
            btnFocus.outlineWidth >= 2,
          failures,
          `[${entry.file}] Copy button #${i} ("${copyAudit.accessibleName}") missing visible :focus-visible ring: ${JSON.stringify(btnFocus)}`
        );
      }

      // 10. Copy button live region announcement (success + mocked clipboard failure) without moving focus
      const firstCopyBtn = allCopyButtons.first();
      await firstCopyBtn.scrollIntoViewIfNeeded();
      await page.keyboard.press("Shift");
      await firstCopyBtn.focus();
      await firstCopyBtn.click();
      await page.waitForTimeout(100);
      const liveText = await page.locator("#luma-status-announcer").textContent();
      assert(
        Boolean(liveText && liveText.toLowerCase().includes("copied")),
        failures,
        `[${entry.file}] Clicking copy button did not announce confirmation in #luma-status-announcer (got: "${liveText}")`
      );
      const focusPreservedOnSuccess = await firstCopyBtn.evaluate((el) => document.activeElement === el);
      assert(
        focusPreservedOnSuccess,
        failures,
        `[${entry.file}] Copy button success moved keyboard focus away from button`
      );

      // Mock clipboard failure and verify polite error announcement without moving focus
      await page.evaluate(() => {
        window.__origExecCommand = document.execCommand;
        document.execCommand = () => false;
        window.__origClipboard = Object.getOwnPropertyDescriptor(Navigator.prototype, "clipboard");
        Object.defineProperty(navigator, "clipboard", {
          configurable: true,
          value: {
            writeText: () => Promise.reject(new Error("Clipboard permission denied")),
          },
        });
      });
      await firstCopyBtn.focus();
      await firstCopyBtn.click();
      await page.waitForTimeout(100);
      const errorLiveText = await page.locator("#luma-status-announcer").textContent();
      assert(
        Boolean(errorLiveText && errorLiveText.toLowerCase().includes("unable to copy")),
        failures,
        `[${entry.file}] Mocked clipboard failure did not announce error in #luma-status-announcer (got: "${errorLiveText}")`
      );
      const focusPreservedOnError = await firstCopyBtn.evaluate((el) => document.activeElement === el);
      assert(
        focusPreservedOnError,
        failures,
        `[${entry.file}] Mocked clipboard failure moved keyboard focus away from copy button`
      );
      await page.evaluate(() => {
        if (window.__origExecCommand) {
          document.execCommand = window.__origExecCommand;
        }
        delete navigator.clipboard;
        if (window.__origClipboard) {
          Object.defineProperty(Navigator.prototype, "clipboard", window.__origClipboard);
        }
      });

      // 11. Page-specific checks
      if (entry.file === "compliance.html") {
        const filterBtns = page.locator(".filter-btn");
        assert((await filterBtns.count()) === 4, failures, `[compliance.html] Expected 4 filter buttons`);

        // Verify dedicated polite live region #inventory-status inside #inventory
        const inventoryStatus = page.locator("#inventory #inventory-status");
        assert(
          (await inventoryStatus.count()) === 1,
          failures,
          `[compliance.html] Missing #inventory-status live region inside #inventory`
        );
        const statusAttrs = await inventoryStatus.evaluate((el) => ({
          hasSrOnly: el.classList.contains("sr-only"),
          role: el.getAttribute("role"),
          ariaLive: el.getAttribute("aria-live"),
          ariaAtomic: el.getAttribute("aria-atomic"),
        }));
        assert(
          statusAttrs.hasSrOnly &&
            statusAttrs.role === "status" &&
            statusAttrs.ariaLive === "polite" &&
            statusAttrs.ariaAtomic === "true",
          failures,
          `[compliance.html] #inventory-status missing required live-region attributes: ${JSON.stringify(statusAttrs)}`
        );

        // Verify initial aria-pressed states across all 4 filter buttons
        const initialPressed = await filterBtns.evaluateAll((btns) =>
          btns.map((b) => ({ filter: b.getAttribute("data-filter"), pressed: b.getAttribute("aria-pressed") }))
        );
        assert(
          JSON.stringify(initialPressed) ===
            JSON.stringify([
              { filter: "all", pressed: "true" },
              { filter: "mit", pressed: "false" },
              { filter: "lgpl", pressed: "false" },
              { filter: "gpl", pressed: "false" },
            ]),
          failures,
          `[compliance.html] Unexpected initial filter aria-pressed states: ${JSON.stringify(initialPressed)}`
        );

        // Click each filter (including re-clicking active filter) and verify aria-pressed, row count, and #inventory-status
        const filterSequence = [
          { index: 1, filter: "mit", expectedRows: 4, label: "MIT / ISC / Crates" },
          { index: 2, filter: "lgpl", expectedRows: 6, label: "LGPL-2.1 / 3.0" },
          { index: 3, filter: "gpl", expectedRows: 3, label: "GPL / MPL" },
          { index: 3, filter: "gpl", expectedRows: 3, label: "GPL / MPL" },
          { index: 0, filter: "all", expectedRows: 10, label: "All (10)" },
        ];
        for (const step of filterSequence) {
          await filterBtns.nth(step.index).click();
          await page.waitForTimeout(80);
          const pressedStates = await filterBtns.evaluateAll((btns) =>
            btns.map((b) => b.getAttribute("aria-pressed"))
          );
          const expectedPressed = [0, 1, 2, 3].map((idx) => (idx === step.index ? "true" : "false"));
          assert(
            JSON.stringify(pressedStates) === JSON.stringify(expectedPressed),
            failures,
            `[compliance.html] After clicking "${step.filter}", expected aria-pressed=${JSON.stringify(expectedPressed)}, got ${JSON.stringify(pressedStates)}`
          );
          const visibleRows = await page.locator("#inventory-body tr:not(.hidden)").count();
          assert(
            visibleRows === step.expectedRows,
            failures,
            `[compliance.html] Filter "${step.filter}" expected ${step.expectedRows} visible rows, got ${visibleRows}`
          );
          const statusText = (await inventoryStatus.textContent())?.trim() || "";
          const expectedStatus = `Showing ${step.expectedRows} of 10 components for ${step.label}.`;
          assert(
            statusText === expectedStatus,
            failures,
            `[compliance.html] Filter "${step.filter}" #inventory-status mismatch: expected "${expectedStatus}", got "${statusText}"`
          );

          // Verify inactive filter buttons restore border-outline-control and pass SC 1.4.11 contrast
          const filterClasses = await filterBtns.evaluateAll((btns) =>
            btns.map((b) => ({
              filter: b.getAttribute("data-filter"),
              pressed: b.getAttribute("aria-pressed"),
              hasOutlineControl: b.classList.contains("border-outline-control"),
              hasOutlineVariant: b.classList.contains("border-outline-variant"),
            }))
          );
          for (const fc of filterClasses) {
            if (fc.pressed === "false") {
              assert(
                fc.hasOutlineControl && !fc.hasOutlineVariant,
                failures,
                `[compliance.html] After clicking "${step.filter}", inactive filter "${fc.filter}" should use border-outline-control (not border-outline-variant): ${JSON.stringify(fc)}`
              );
            }
          }
          const toggledContrast = await auditNonTextControlContrast(page, ".filter-btn");
          assert(
            toggledContrast.auditedCount === 4 && toggledContrast.violations.length === 0,
            failures,
            `[compliance.html] After clicking "${step.filter}", .filter-btn SC 1.4.11 contrast check failed: ${JSON.stringify(toggledContrast.violations)}`
          );
        }

        assert(
          (await page.locator("#inventory table caption.sr-only").count()) === 1,
          failures,
          `[compliance.html] Inventory table missing <caption class="sr-only">`
        );
        const colHeaders = await page.locator('#inventory table th[scope="col"]').count();
        assert(colHeaders === 4, failures, `[compliance.html] Expected 4 <th scope="col">, got ${colHeaders}`);

        // Verify dark-mode matte outline-variant table row dividers (never Tailwind default #e5e7eb)
        const tableDividerAudit = await page.evaluate(() => {
          const tbody = document.getElementById("inventory-body");
          if (!tbody) {
            return { found: false, hasDivideOutline: false, rows: [] };
          }
          const rows = Array.from(tbody.querySelectorAll("tr")).slice(1).map((tr, idx) => {
            const style = getComputedStyle(tr);
            return {
              rowIndex: idx + 1,
              borderTopWidth: Number.parseFloat(style.borderTopWidth || "0"),
              borderTopColor: style.borderTopColor,
            };
          });
          return {
            found: true,
            hasDivideOutline: tbody.classList.contains("divide-outline-variant"),
            rows,
          };
        });
        assert(
          tableDividerAudit.found && tableDividerAudit.hasDivideOutline,
          failures,
          `[compliance.html] #inventory-body missing divide-outline-variant class`
        );
        for (const r of tableDividerAudit.rows) {
          assert(
            r.borderTopWidth >= 1 &&
              r.borderTopColor === "rgb(78, 69, 58)" &&
              r.borderTopColor !== "rgb(229, 231, 235)",
            failures,
            `[compliance.html] #inventory-body row #${r.rowIndex} has invalid divider border: ${JSON.stringify(r)}`
          );
        }

        // Verify previously exposed decorative icons in ABI isolation & pre-tag checklist carry aria-hidden="true"
        const complianceDecorIcons = await page.evaluate(() => {
          const names = Array.from(document.querySelectorAll('#abi-isolation .material-symbols-outlined'))
            .filter((el) => el.getAttribute("aria-hidden") === "true")
            .map((el) => el.textContent?.trim());
          return names;
        });
        for (const requiredIcon of ["verified_user", "hub", "fact_check"]) {
          assert(
            complianceDecorIcons.includes(requiredIcon),
            failures,
            `[compliance.html] Missing aria-hidden="true" decorative icon "${requiredIcon}" in #abi-isolation`
          );
        }
        const pendingHiddenCount = complianceDecorIcons.filter((n) => n === "pending").length;
        assert(
          pendingHiddenCount === 3,
          failures,
          `[compliance.html] Expected 3 aria-hidden="true" "pending" icons in #abi-isolation, got ${pendingHiddenCount}`
        );
      }

      if (entry.file === "architecture.html") {
        const headingLevels = await page.evaluate(() =>
          Array.from(document.querySelectorAll("h1, h2, h3, h4, h5, h6")).map((el) => Number(el.tagName.slice(1)))
        );
        for (let i = 1; i < headingLevels.length; i += 1) {
          assert(
            headingLevels[i] <= headingLevels[i - 1] + 1,
            failures,
            `[architecture.html] Skipped heading level: h${headingLevels[i - 1]} -> h${headingLevels[i]} (${headingLevels.join(",")})`
          );
        }
      }

      // 12. Track 3 compliance disclosure guardrails
      const bodyText = await page.locator("body").innerText();
      assert(
        bodyText.includes("NOT MIT-only") || bodyText.includes("NEVER MIT-only"),
        failures,
        `[${entry.file}] Missing Track 3 combined-binary non-MIT-only disclosure`
      );
      if (entry.file === "index.html" || entry.file === "downloads.html") {
        assert(
          /x86_64/i.test(bodyText) && !/aarch64/i.test(bodyText),
          failures,
          `[${entry.file}] Expected x86_64-only scope without legacy aarch64 references`
        );
      }
    }

    assert(totalScrollRegions === 12, failures, `Expected 12 total overflow-x-auto containers across 4 pages, got ${totalScrollRegions}`);
    assert(totalCopyButtons === 10, failures, `Expected 10 total copy buttons across 4 pages, got ${totalCopyButtons}`);
    assert(totalIconCopyButtons === 8, failures, `Expected 8 total icon-only copy buttons across 4 pages, got ${totalIconCopyButtons}`);
  } finally {
    await browser.close();
    server.close();
  }

  if (failures.length > 0) {
    console.error(`WCAG 2.2 verification FAILED with ${failures.length} issue(s):`);
    for (const f of failures) {
      console.error(`  - ${f}`);
    }
    process.exit(1);
  }

  console.log(
    `WCAG 2.2 verification PASSED: 4 pages x 3 viewports (320x568, 390x844, 1280x800), 0 axe-core violations, 0 SC 1.4.11 non-text contrast failures, 0 horizontal overflow, 0 SC 2.4.11 Shift+Tab header-obscured controls, ${totalScrollRegions} focusable scroll regions, ${totalCopyButtons} 44px+ non-overlapping copy buttons.`
  );
}

run().catch((err) => {
  console.error(err);
  process.exit(1);
});
