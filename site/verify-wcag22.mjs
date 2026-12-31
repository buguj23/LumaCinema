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
  { file: "index.html", expectedScrollRegions: 1, expectedIconCopyButtons: 0, expectedMobileLinks: 6 },
  { file: "downloads.html", expectedScrollRegions: 10, expectedIconCopyButtons: 10, expectedMobileLinks: 4 },
  { file: "architecture.html", expectedScrollRegions: 2, expectedIconCopyButtons: 0, expectedMobileLinks: 4 },
  { file: "compliance.html", expectedScrollRegions: 1, expectedIconCopyButtons: 2, expectedMobileLinks: 4 },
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
  let totalIconCopyButtons = 0;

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
          const mobileCurrentCount = await panel.locator('a[aria-current="page"]').count();
          assert(
            mobileCurrentCount === 1,
            failures,
            `[${entry.file} @ ${vp.name}] Expected 1 aria-current="page" in mobile panel, got ${mobileCurrentCount}`
          );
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
          const desktopCurrent = await page
            .locator('header nav[aria-label="Primary Navigation"] .hidden.md\\:flex a[aria-current="page"]')
            .count();
          assert(
            desktopCurrent === 1,
            failures,
            `[${entry.file} @ ${vp.name}] Expected 1 desktop nav link with aria-current="page", got ${desktopCurrent}`
          );

          if (screenshotsDir) {
            await page.screenshot({ path: path.join(screenshotsDir, `${stem}-desktop.png`) });
          }
        }

        // Capture 320px closed screenshot for visual reflow verification
        if (screenshotsDir && vp.name === "320x568") {
          await page.screenshot({ path: path.join(screenshotsDir, `${stem}-320px.png`) });
        }
      }

      // Per-page structural & interactive checks (run once at 1280x800)
      await page.setViewportSize({ width: 1280, height: 800 });
      await page.goto(url, { waitUntil: "networkidle" });

      // 5. Skip link & main landmark
      const skipLink = page.locator('a.skip-link[href="#main-content"]');
      assert((await skipLink.count()) === 1, failures, `[${entry.file}] Missing skip link to #main-content`);
      assert((await page.locator("main#main-content").count()) === 1, failures, `[${entry.file}] Missing <main id="main-content">`);
      await skipLink.focus();
      const skipVisible = await skipLink.evaluate((el) => {
        const style = getComputedStyle(el);
        return parseFloat(style.opacity) > 0.9 && el.getBoundingClientRect().top >= 0;
      });
      assert(skipVisible, failures, `[${entry.file}] Skip link did not become visible on focus`);

      // 6. Footer Navigation landmark with all 4 internal links
      const footerNav = page.locator('footer nav[aria-label="Footer Navigation"]');
      assert((await footerNav.count()) === 1, failures, `[${entry.file}] Missing <nav aria-label="Footer Navigation">`);
      for (const href of ["index.html", "downloads.html", "architecture.html", "compliance.html"]) {
        assert(
          (await footerNav.locator(`a[href="${href}"]`).count()) >= 1,
          failures,
          `[${entry.file}] Footer Navigation missing link to ${href}`
        );
      }

      // 7. All overflow-x-auto containers focusable with role="region" and aria-label
      const scrollRegions = await page.evaluate(() => {
        const els = Array.from(document.querySelectorAll(".overflow-x-auto"));
        return els.map((el) => ({
          tag: el.tagName,
          tabindex: el.getAttribute("tabindex"),
          role: el.getAttribute("role"),
          ariaLabel: el.getAttribute("aria-label"),
        }));
      });
      totalScrollRegions += scrollRegions.length;
      assert(
        scrollRegions.length === entry.expectedScrollRegions,
        failures,
        `[${entry.file}] Expected ${entry.expectedScrollRegions} overflow-x-auto containers, got ${scrollRegions.length}`
      );
      scrollRegions.forEach((r, idx) => {
        assert(
          r.tabindex === "0" && r.role === "region" && Boolean(r.ariaLabel && r.ariaLabel.trim()),
          failures,
          `[${entry.file}] overflow-x-auto #${idx} missing tabindex/role/aria-label: ${JSON.stringify(r)}`
        );
      });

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

      // 9. Icon-only copy buttons >= 32x32 CSS px with aria-label
      const iconCopyButtons = page.locator("button[data-copy-text]");
      const iconCopyCount = await iconCopyButtons.count();
      totalIconCopyButtons += iconCopyCount;
      assert(
        iconCopyCount === entry.expectedIconCopyButtons,
        failures,
        `[${entry.file}] Expected ${entry.expectedIconCopyButtons} icon-only copy buttons, got ${iconCopyCount}`
      );
      for (let i = 0; i < iconCopyCount; i += 1) {
        const btn = iconCopyButtons.nth(i);
        const box = await btn.boundingBox();
        const ariaLabel = await btn.getAttribute("aria-label");
        assert(
          box && box.width >= 32 && box.height >= 32,
          failures,
          `[${entry.file}] Icon-only copy button #${i} smaller than 32x32: ${JSON.stringify(box)}`
        );
        assert(
          Boolean(ariaLabel && ariaLabel.trim()),
          failures,
          `[${entry.file}] Icon-only copy button #${i} missing aria-label`
        );
      }

      // 10. Copy button live region announcement
      const firstCopyBtn = page.locator("button[data-copy-text], button[data-copy-target]").first();
      await firstCopyBtn.click();
      await page.waitForTimeout(100);
      const liveText = await page.locator("#luma-status-announcer").textContent();
      assert(
        Boolean(liveText && liveText.toLowerCase().includes("copied")),
        failures,
        `[${entry.file}] Clicking copy button did not announce confirmation in #luma-status-announcer (got: "${liveText}")`
      );

      // 11. Page-specific checks
      if (entry.file === "compliance.html") {
        const filterBtns = page.locator(".filter-btn");
        assert((await filterBtns.count()) === 4, failures, `[compliance.html] Expected 4 filter buttons`);
        assert(
          (await filterBtns.nth(0).getAttribute("aria-pressed")) === "true",
          failures,
          `[compliance.html] First filter button should start with aria-pressed="true"`
        );
        await filterBtns.nth(2).click();
        await page.waitForTimeout(100);
        assert(
          (await filterBtns.nth(2).getAttribute("aria-pressed")) === "true" &&
            (await filterBtns.nth(0).getAttribute("aria-pressed")) === "false",
          failures,
          `[compliance.html] Clicking filter button did not update aria-pressed states`
        );
        const filterAnnouncement = await page.locator("#luma-status-announcer").textContent();
        assert(
          Boolean(filterAnnouncement && /showing \d+ of 10/i.test(filterAnnouncement)),
          failures,
          `[compliance.html] Filter button click did not announce row count (got: "${filterAnnouncement}")`
        );
        assert(
          (await page.locator("#inventory table caption").count()) === 1,
          failures,
          `[compliance.html] Inventory table missing <caption>`
        );
        const colHeaders = await page.locator('#inventory table th[scope="col"]').count();
        assert(colHeaders === 4, failures, `[compliance.html] Expected 4 <th scope="col">, got ${colHeaders}`);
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
          /aarch64/i.test(bodyText) && /unbuilt/i.test(bodyText),
          failures,
          `[${entry.file}] Missing aarch64 unbuilt/uncertified disclosure`
        );
      }
    }

    assert(totalScrollRegions === 14, failures, `Expected 14 total overflow-x-auto containers across 4 pages, got ${totalScrollRegions}`);
    assert(totalIconCopyButtons === 12, failures, `Expected 12 total icon-only copy buttons across 4 pages, got ${totalIconCopyButtons}`);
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
    `WCAG 2.2 verification PASSED: 4 pages x 3 viewports (320x568, 390x844, 1280x800), 0 axe-core violations, 0 horizontal overflow, ${totalScrollRegions} focusable scroll regions, ${totalIconCopyButtons} icon-only 32px+ copy buttons.`
  );
}

run().catch((err) => {
  console.error(err);
  process.exit(1);
});
