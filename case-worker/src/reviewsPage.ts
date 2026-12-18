import { mkdirSync } from "node:fs";
import { writeFile } from "node:fs/promises";
import { join } from "node:path";
import { createHash } from "node:crypto";
import type { BrowserContext, Page, Response } from "playwright";
import type { Config, Region, ReviewMarketplace, ReviewItem } from "./types.js";

const SWITCHER_CURRENT = ".dropdown-account-switcher-header-label-regional";
const SWITCHER_PAGE_PATH = "/account-switcher/default/merchantMarketplace";

function log(msg: string) {
  process.stderr.write(msg + "\n");
}

function emitReview(r: ReviewItem) {
  log(`@@review-result ${JSON.stringify(r)}`);
}

function md5Hash(str: string): string {
  return createHash("md5").update(str).digest("hex");
}

export async function currentMarketplace(page: Page): Promise<string> {
  const el = page.locator(SWITCHER_CURRENT).first();
  const text = await el.innerText({ timeout: 5000 }).catch(() => "");
  return (text ?? "").trim();
}

async function dumpDebug(page: Page, dir: string, tag: string): Promise<void> {
  mkdirSync(dir, { recursive: true });
  await writeFile(join(dir, `${tag}.html`), await page.content()).catch(() => {});
  await page.screenshot({ path: join(dir, `${tag}.png`), fullPage: true }).catch(() => {});
  log(`[reviews] debug dump: ${join(dir, tag)}.{html,png}`);
}

async function settle(page: Page): Promise<void> {
  await page.waitForLoadState("networkidle", { timeout: 8000 }).catch(() => {});
  await page.waitForTimeout(2000);
}

function reviewsUrlForRegion(domain: string, region: Region): string {
  if (region === "jp") {
    if (domain.includes("japan")) {
      return `https://${domain}/brand-customer-reviews/ref=xx_crvws_dnav_xx`;
    }
    return `https://sellercentral-japan.amazon.com/brand-customer-reviews/ref=xx_crvws_dnav_xx`;
  }
  return `https://${domain}/brand-customer-reviews/ref=xx_crvws_dnav_xx`;
}

const guardedContexts = new WeakSet<BrowserContext>();

function setupTabGuard(ctx: BrowserContext): void {
  if (guardedContexts.has(ctx)) return;
  guardedContexts.add(ctx);

  ctx.on("page", async (p) => {
    const pages = ctx.pages();
    if (pages.length > 1) {
      log(`[reviews] detected auxiliary tab — closing`);
      await p.close().catch(() => {});
    }
  });
}

/** Ensure exactly ONE tab is open in the browser context to prevent empty tab clutter. */
async function ensureSingleTab(ctx: BrowserContext): Promise<Page> {
  const pages = ctx.pages();
  for (let i = 1; i < pages.length; i++) {
    const p = pages[i];
    if (p) await p.close().catch(() => {});
  }
  return pages[0] ?? (await ctx.newPage());
}

const KNOWN_API_REVIEW_KEYS = new Set([
  "asin",
  "asinThumbnail",
  "asinTitle",
  "asinTotalReviewCount",
  "asinWeightedStarRating",
  "brandName",
  "childAsin",
  "reviewAuthorPublicName",
  "reviewCreatedTimestamp",
  "reviewHasImages",
  "reviewId",
  "reviewIsRepliedTo",
  "reviewIsVideo",
  "reviewMarkedAsDone",
  "reviewRating",
  "reviewText",
  "reviewTitle",
  "isDigitalOrder",
  "isBuyerOptedOut",
]);

interface ApiReviewRecord {
  reviewId?: string;
  reviewHasImages?: boolean;
  reviewIsVideo?: boolean;
  [key: string]: unknown;
}

interface BufferedApiResponse {
  url: string;
  status: number;
  body: unknown;
}

/**
 * Passively captures Seller Central's GET /brandcustomerreviews/api/reviews
 * XHR responses while navigating and paginating the Brand Customer Reviews page.
 * Zero extra network requests are sent.
 */
class ApiReviewsCapture {
  readonly byId = new Map<string, ApiReviewRecord>();
  private buffered: BufferedApiResponse[] = [];
  private dumpCounter = 0;
  private epoch = 0;
  private loggedKeys = false;
  private attachedPage: Page | null = null;
  private readonly pending = new Set<Promise<void>>();
  private readonly country: string;

  private readonly onResponse = (res: Response) => {
    const url = res.url();
    if (!url.toLowerCase().includes("/brandcustomerreviews/api/reviews")) return;
    if (res.request().method() !== "GET") return;
    if (url.toLowerCase().includes("/messages")) return;
    const status = res.status();
    if (status < 200 || status >= 300) return;

    const myEpoch = this.epoch;
    const p = (async () => {
      try {
        const body = await res.json();
        if (myEpoch !== this.epoch) return;
        this.buffered.push({ url, status, body });

        const list: ApiReviewRecord[] = Array.isArray((body as any)?.reviews)
          ? (body as any).reviews
          : (body as any)?.review && typeof (body as any).review === "object"
            ? [(body as any).review]
            : [];

        let withImages = 0;
        let withVideo = 0;
        for (const item of list) {
          if (!item || typeof item !== "object") continue;
          const id = typeof item.reviewId === "string" ? item.reviewId : "";
          if (id) this.byId.set(id, item);
          if (item.reviewHasImages) withImages++;
          if (item.reviewIsVideo) withVideo++;
        }

        if (list.length > 0) {
          const firstKeys = Object.keys(list[0]!).sort();
          const extraKeys = firstKeys.filter((k) => !KNOWN_API_REVIEW_KEYS.has(k));
          let suffix = "";
          if (!this.loggedKeys) {
            this.loggedKeys = true;
            suffix = extraKeys.length > 0
              ? ` | EXTRA keys=[${extraKeys.join(", ")}] | all keys=[${firstKeys.join(", ")}]`
              : ` | keys=[${firstKeys.join(", ")}]`;
          } else if (extraKeys.length > 0) {
            suffix = ` | EXTRA keys=[${extraKeys.join(", ")}]`;
          }
          log(
            `[reviews:${this.country}] API captured ${list.length} review(s)` +
            ` (reviewHasImages=${withImages}, reviewIsVideo=${withVideo})${suffix}`
          );
        }
      } catch (e) {
        log(`[reviews:${this.country}] API capture parse error: ${(e as Error).message ?? e}`);
      }
    })();

    this.pending.add(p);
    void p.finally(() => this.pending.delete(p));
  };

  constructor(country: string) {
    this.country = country;
  }

  attach(page: Page): void {
    if (this.attachedPage === page) return;
    this.detach();
    this.attachedPage = page;
    page.on("response", this.onResponse);
  }

  detach(): void {
    if (this.attachedPage) {
      this.attachedPage.off("response", this.onResponse);
      this.attachedPage = null;
    }
  }

  /** Discard responses captured before switching to the target marketplace. */
  reset(): void {
    this.epoch++;
    this.byId.clear();
    this.buffered = [];
    this.loggedKeys = false;
  }

  async flush(): Promise<void> {
    while (this.pending.size > 0) {
      await Promise.allSettled([...this.pending]);
    }
  }

  async dumpBuffered(dir: string): Promise<void> {
    if (this.buffered.length === 0) return;
    mkdirSync(dir, { recursive: true });
    const items = this.buffered;
    this.buffered = [];
    for (const entry of items) {
      this.dumpCounter++;
      const outPath = join(dir, `api-reviews-${this.dumpCounter}.json`);
      await writeFile(outPath, JSON.stringify(entry, null, 2), "utf8").catch(() => {});
      log(`[reviews:${this.country}] API debug dump: ${outPath}`);
    }
  }
}

export async function openReviewsFor(
  ctx: BrowserContext,
  domain: string,
  region: Region,
  mp: ReviewMarketplace,
  debugDir: string,
  capture?: ApiReviewsCapture
): Promise<Page> {
  setupTabGuard(ctx);

  await ctx.addInitScript(() => {
    try {
      (window as any).open = (url?: string | URL) => {
        if (url) window.location.href = url.toString();
        return window;
      };
    } catch (_) {}
  }).catch(() => {});

  let page = await ensureSingleTab(ctx);
  capture?.attach(page);
  const targetUrl = reviewsUrlForRegion(domain, region);

  log(`[reviews:${mp.country}] opening reviews page: ${targetUrl}`);
  await page.goto(targetUrl, { waitUntil: "domcontentloaded" });
  await settle(page);

  let current = await currentMarketplace(page);
  if (current === mp.countryName || !mp.countryName) {
    log(`[reviews:${mp.country}] already on target marketplace "${current || mp.country}"`);
    return page;
  }

  log(`[reviews:${mp.country}] page shows "${current}" — switching to "${mp.countryName}"…`);
  capture?.reset();
  const switcherUrl = `https://${domain}${SWITCHER_PAGE_PATH}?returnTo=${encodeURIComponent("/brand-customer-reviews/ref=xx_crvws_dnav_xx")}`;
  await page.goto(switcherUrl, { waitUntil: "domcontentloaded" }).catch(() => {});
  await settle(page);

  const row = page.getByText(mp.countryName, { exact: true }).first();
  if (await row.waitFor({ state: "visible", timeout: 15_000 }).then(() => true).catch(() => false)) {
    await row.click().catch(() => {});
    log(`[reviews:${mp.country}] selected "${mp.countryName}", confirming…`);

    // Remove target="_blank" from form/links so clicking does not open new tabs
    await page.evaluate(() => {
      document.querySelectorAll('a[target="_blank"], form[target="_blank"], kat-link[target="_blank"]').forEach((el) => {
        el.removeAttribute("target");
      });
    }).catch(() => {});

    const btn = page.getByRole("button", { name: /select account/i }).first();
    if (await btn.count()) {
      await Promise.all([
        page.waitForNavigation({ waitUntil: "domcontentloaded" }).catch(() => {}),
        btn.click().catch(() => {}),
      ]);
    }
  } else {
    log(`[reviews:${mp.country}] "${mp.countryName}" not found on account-switcher page`);
    await dumpDebug(page, debugDir, `switcher-failed-${mp.country}`);
  }

  // Close any second tab that might have been spawned during account switch
  page = await ensureSingleTab(ctx);
  capture?.attach(page);

  if (!page.url().includes("/brand-customer-reviews")) {
    capture?.reset();
    await page.goto(targetUrl, { waitUntil: "domcontentloaded" });
  }
  await settle(page);

  current = await currentMarketplace(page);
  log(`[reviews:${mp.country}] landed on "${current}"`);
  return page;
}

export async function scrapeReviewsFor(
  ctx: BrowserContext,
  cfg: Config,
  region: Region,
  mp: ReviewMarketplace,
  dumpDir: string,
  skipImageReviewIds: ReadonlySet<string> = new Set()
): Promise<ReviewItem[]> {
  const rc = cfg.regions[region];
  const domain = rc.domain;
  const mpDumpDir = join(dumpDir, mp.country);

  const capture = new ApiReviewsCapture(mp.country);
  const reviews: ReviewItem[] = [];
  const seenIds = new Set<string>();

  try {
    let page = await openReviewsFor(ctx, domain, region, mp, mpDumpDir, capture);
    capture.attach(page);

    // Determine total pages from the page DOM
    const paginationInfo = await page.evaluate(() => {
      // 1. Check form input max attribute
      const input = document.querySelector('form input[type="number"]') as HTMLInputElement | null;
      if (input) {
        const maxAttr = input.getAttribute("max") || input.getAttribute("aria-valuemax");
        if (maxAttr) {
          const m = parseInt(maxAttr, 10);
          if (m > 0) return { totalPages: m };
        }
      }
      // 2. Check text "of N" in form or pagination
      const ofMatch = document.body.innerText.match(/Page\s+\d+\s+of\s+(\d+)/i);
      if (ofMatch && ofMatch[1]) {
        return { totalPages: parseInt(ofMatch[1], 10) };
      }
      // 3. Check kat-pagination total-items and items-per-page
      const kp = document.querySelector("kat-pagination");
      if (kp) {
        const total = parseInt(kp.getAttribute("total-items") || "0", 10);
        const perPage = parseInt(kp.getAttribute("items-per-page") || "10", 10);
        if (total > 0 && perPage > 0) {
          return { totalPages: Math.ceil(total / perPage) };
        }
      }
      return { totalPages: 1 };
    }).catch(() => ({ totalPages: 1 }));

    const totalPages = Math.min(Math.max(paginationInfo.totalPages, 1), 30);
    log(`[reviews:${mp.country}] detected ${totalPages} page(s) of reviews.`);

    for (let pageIdx = 1; pageIdx <= totalPages; pageIdx++) {
      log(`[reviews:${mp.country}] scraping page ${pageIdx}/${totalPages}…`);
      await dumpDebug(page, mpDumpDir, `page-${pageIdx}`);

      // Wait for review container elements to be visible
      await page.locator(".reviewContainer, kat-table, table").first()
        .waitFor({ state: "visible", timeout: 8000 }).catch(() => {});

      await capture.flush();
      await capture.dumpBuffered(mpDumpDir);

      // Evaluate in page DOM without any nested named functions (prevents __name reference error)
      const pageReviews = await page.evaluate((countryCode: string) => {
        // Define __name if esbuild injects it into serialized code
        if (typeof (window as any).__name !== "function") {
          (window as any).__name = (f: any) => f;
        }

        const items: Array<{
          id: string;
          country: string;
          asin: string;
          productTitle: string;
          imageUrl: string;
          stars: number;
          date: string;
          link: string;
          title: string;
          text: string;
        }> = [];

        // Primary extraction: Seller Central .reviewContainer elements
        const containers = Array.from(document.querySelectorAll(".reviewContainer"));
        if (containers.length > 0) {
          for (const c of containers) {
            const testid = c.getAttribute("data-testid") || "";
            let reviewId = testid ? testid.replace(/^review-/, "") : "";

            // Star rating
            let stars = 0;
            const starEl = c.querySelector("kat-star-rating.reviewRating, kat-star-rating");
            if (starEl) {
              const val = starEl.getAttribute("value");
              if (val) stars = Math.round(parseFloat(val));
            }
            if (!stars) {
              const alt = c.querySelector(".a-icon-alt, [aria-label*='star'], [aria-label*='étoile']");
              if (alt) {
                const m = (alt.getAttribute("aria-label") || alt.textContent || "").match(/([1-5])/);
                if (m && m[1]) stars = parseInt(m[1], 10);
              }
            }

            // Date / author line
            let date = "";
            const dateEl = c.querySelector(".css-g7g1lz, [data-hook='review-date']");
            if (dateEl) {
              date = (dateEl.textContent || "").trim();
            }

            // Review title
            let title = "";
            const titleEl = c.querySelector('[id$="-title"], [data-hook="review-title"], h4, h5');
            if (titleEl) {
              title = (titleEl.textContent || "").trim();
            }

            // Review body
            let text = "";
            const bodyEl = c.querySelector('[id^="review-content-"], [data-hook="review-body"]');
            if (bodyEl) {
              text = (bodyEl.textContent || "").trim();
            }

            // Review link
            let link = "";
            const linkEl = c.querySelector('kat-link[href*="customer-reviews"], a[href*="customer-reviews"]');
            if (linkEl) {
              link = linkEl.getAttribute("href") || "";
              if (!reviewId) {
                const idMatch = link.match(/customer-reviews\/([A-Z0-9]+)/);
                if (idMatch && idMatch[1]) reviewId = idMatch[1];
              }
            }

            // Product details inside .asinDetail
            let asin = "";
            let productTitle = "";
            let imageUrl = "";
            const asinDiv = c.querySelector(".asinDetail");
            if (asinDiv) {
              const img = asinDiv.querySelector("img");
              if (img) imageUrl = img.getAttribute("src") || "";

              const h5 = asinDiv.querySelector("h5");
              if (h5) {
                const kl = h5.querySelector("kat-link");
                productTitle = (kl ? kl.getAttribute("label") : "") || (h5.textContent || "").trim();
              }

              // Extract child ASIN and parent ASIN
              const rows = Array.from(asinDiv.querySelectorAll(".css-yyccc7, div"));
              for (const r of rows) {
                const rText = r.textContent || "";
                if (rText.includes("Child ASIN")) {
                  const parts = rText.split("Child ASIN");
                  if (parts[1]) {
                    const m = parts[1].match(/([A-Z0-9]{10})/);
                    if (m && m[1]) asin = m[1];
                  }
                }
                if (!asin && rText.includes("Parent ASIN")) {
                  const parts = rText.split("Parent ASIN");
                  if (parts[1]) {
                    const m = parts[1].match(/([A-Z0-9]{10})/);
                    if (m && m[1]) asin = m[1];
                  }
                }
              }

              if (!asin) {
                const dpLink = asinDiv.querySelector('a[href*="/dp/"], kat-link[href*="/dp/"]');
                if (dpLink) {
                  const href = dpLink.getAttribute("href") || "";
                  const m = href.match(/\/dp\/([A-Z0-9]{10})/);
                  if (m && m[1]) asin = m[1];
                }
              }
            }

            if (title || text || stars > 0) {
              if (!reviewId) {
                reviewId = asin + "_" + (title.slice(0, 15) + "_" + text.slice(0, 15)).replace(/\s+/g, "_");
              }
              items.push({
                id: reviewId,
                country: countryCode,
                asin,
                productTitle,
                imageUrl,
                stars,
                date,
                link,
                title,
                text,
              });
            }
          }
        }

        // Fallback: table rows
        if (items.length === 0) {
          const rows = Array.from(document.querySelectorAll("kat-table tr, table tbody tr"));
          for (const row of rows) {
            const rowText = (row.textContent || "").trim();
            if (!rowText || rowText.includes("Star rating")) continue;

            let stars = 0;
            const starMatch = rowText.match(/([1-5])(?:\.[0-9])?\s*(?:out of|\/|stars?|étoiles?)/i);
            if (starMatch && starMatch[1]) stars = parseInt(starMatch[1], 10);

            const imgEl = row.querySelector("img");
            const imageUrl = imgEl ? (imgEl.getAttribute("src") || "") : "";

            let asin = "";
            const asinMatch = rowText.match(/\b(B[0-9A-Z]{9})\b/);
            if (asinMatch && asinMatch[1]) asin = asinMatch[1];

            let link = "";
            const aLink = row.querySelector('a[href*="customer-reviews"]');
            if (aLink) link = aLink.getAttribute("href") || "";

            items.push({
              id: asin + "_" + rowText.slice(0, 30).replace(/\s+/g, "_"),
              country: countryCode,
              asin,
              productTitle: "",
              imageUrl,
              stars,
              date: "",
              link,
              title: "",
              text: rowText,
            });
          }
        }

        return items;
      }, mp.country);

      log(`[reviews:${mp.country}] page ${pageIdx}: extracted ${pageReviews.length} review(s)`);

      let newOnThisPage = 0;
      for (const r of pageReviews) {
        const stableId = r.id || md5Hash(`${r.country}-${r.asin}-${r.date}-${r.title}-${r.text}`);
        const apiRec = capture.byId.get(stableId);
        const enriched: ReviewItem = {
          ...r,
          id: stableId,
          ...(apiRec
            ? {
                hasImages: Boolean(apiRec.reviewHasImages),
                hasVideo: Boolean(apiRec.reviewIsVideo),
              }
            : {}),
        };
        if (!seenIds.has(stableId)) {
          seenIds.add(stableId);
          reviews.push(enriched);
          emitReview(enriched);
          newOnThisPage++;
        }
      }

      if (pageIdx > 1 && newOnThisPage === 0) {
        log(`[reviews:${mp.country}] no new reviews on page ${pageIdx} — ending pagination.`);
        break;
      }

      if (pageIdx >= totalPages) {
        log(`[reviews:${mp.country}] reached last page (${pageIdx}/${totalPages}).`);
        break;
      }

      const firstIdBefore = pageReviews[0]?.id || "";

      // Navigate to next page using the form input and Go button
      const nextPage = pageIdx + 1;
      log(`[reviews:${mp.country}] navigating to page ${nextPage}…`);

      const pageInput = page.locator('form input[type="number"]').first();
      const goBtn = page.locator('form kat-button[label="Go"], form kat-button[form-action="submit"], form kat-button, form button').first();

      let navSuccess = false;
      if (await pageInput.count()) {
        await pageInput.fill(String(nextPage)).catch(() => {});
        await pageInput.press("Enter").catch(() => {});
        if (await goBtn.count()) {
          await goBtn.click().catch(() => {});
        }
        navSuccess = true;
      }

      if (!navSuccess) {
        // Fallback: click next in kat-pagination or direct page button
        const nextBtn = page.locator(
          `kat-pagination button:has-text("${nextPage}"), ` +
          'kat-pagination button[aria-label*="next" i], kat-pagination [aria-label*="next" i], ' +
          'kat-pagination button:has-text(">"), li.a-last a, button[aria-label*="next" i]'
        ).first();
        if (await nextBtn.isVisible().catch(() => false)) {
          await nextBtn.click().catch(() => {});
          navSuccess = true;
        } else {
          log(`[reviews:${mp.country}] no further pagination controls available.`);
          break;
        }
      }

      // Wait for the reviews container to reflect the new page (first item changes)
      if (firstIdBefore) {
        await page.waitForFunction(
          (oldId) => {
            const first = document.querySelector(".reviewContainer");
            if (!first) return false;
            const testid = first.getAttribute("data-testid") || "";
            return testid && !testid.includes(oldId);
          },
          firstIdBefore,
          { timeout: 5000 }
        ).catch(() => {});
      }
      await settle(page);

      // Keep single tab in case any click created a tab
      page = await ensureSingleTab(ctx);
      capture.attach(page);
    }

    await capture.flush();
    await capture.dumpBuffered(mpDumpDir);

    // Fetch customer-uploaded review images for reviews flagged with reviewHasImages=true
    // that haven't already been downloaded/cached locally.
    const reviewsNeedingImages = reviews.filter(
      (r) => r.hasImages && Boolean(r.link) && !skipImageReviewIds.has(r.id)
    );
    if (reviewsNeedingImages.length > 0) {
      log(
        `[reviews:${mp.country}] fetching customer photos for ${reviewsNeedingImages.length} review(s)…`
      );
      capture.detach(); // done with Seller Central API interception for this marketplace

      for (let i = 0; i < reviewsNeedingImages.length; i++) {
        const r = reviewsNeedingImages[i]!;
        if (page.isClosed()) {
          log(`[reviews:${mp.country}] browser closed — stopping photo fetch.`);
          break;
        }
        const outcome = await fetchCustomerReviewImages(page, mp.country, r, mpDumpDir);
        if (outcome.status === "captcha") {
          log(
            `[reviews:${mp.country}] CAPTCHA/verification gate encountered on storefront — ` +
            `skipping remaining customer photo fetches for ${mp.country}.`
          );
          break;
        }
        if (outcome.status === "signin_timeout") {
          log(
            `[reviews:${mp.country}] storefront sign-in timed out — ` +
            `skipping remaining customer photo fetches for ${mp.country}.`
          );
          break;
        }
        if (outcome.status === "closed") {
          log(`[reviews:${mp.country}] browser closed — stopping photo fetch.`);
          break;
        }
        if (outcome.status === "ok" && outcome.urls.length > 0) {
          r.reviewImageUrls = outcome.urls;
          r.reviewImagesChecked = true;
          emitReview(r);
          log(`[reviews:${mp.country}] review ${r.id}: found ${outcome.urls.length} customer image(s).`);
        } else if (outcome.status === "ok") {
          log(
            `[reviews:${mp.country}] review ${r.id}: page loaded but 0 customer images matched — ` +
            `see ${join(mpDumpDir, `review-${r.id}`)}.{html,png}`
          );
        }

        if (i + 1 < reviewsNeedingImages.length) {
          await page.waitForTimeout(1800).catch(() => {});
        }
      }
    }
  } finally {
    capture.detach();
  }

  log(`[reviews:${mp.country}] finished: total ${reviews.length} review(s) collected.`);
  return reviews;
}

type StorefrontGate = "ok" | "signin" | "captcha" | "loading";

function urlPathname(rawUrl: string): string {
  try {
    return new URL(rawUrl).pathname.toLowerCase();
  } catch {
    return "";
  }
}

async function detectStorefrontGate(page: Page): Promise<StorefrontGate> {
  const pathname = urlPathname(page.url());
  if (pathname.includes("/errors/validatecaptcha")) {
    return "captcha";
  }
  if (pathname.startsWith("/ap/") || pathname.startsWith("/ax/")) {
    return "signin";
  }
  return await page.evaluate(() => {
    if (
      document.querySelector(
        'form[action*="validateCaptcha"], input#captchacharacters'
      )
    ) {
      return "captcha" as const;
    }
    if (
      document.querySelector(
        'form[name="signIn"], input#ap_email, input#ap_email_login, input#ap_password, ' +
        'input#auth-mfa-otpcode, input[name="otpCode"], input[name="password"]'
      )
    ) {
      return "signin" as const;
    }
    if (
      document.querySelector(
        '[data-hook="review"], [data-hook="ReviewMediaList"], .review-image-tile, #nav-link-accountList'
      )
    ) {
      return "ok" as const;
    }
    return "loading" as const;
  }).catch(() => "loading" as const);
}

interface FetchImagesOutcome {
  status: "ok" | "captcha" | "signin_timeout" | "closed" | "error";
  urls: string[];
}

async function fetchCustomerReviewImages(
  page: Page,
  countryCode: string,
  review: ReviewItem,
  mpDumpDir: string
): Promise<FetchImagesOutcome> {
  try {
    log(`[reviews:${countryCode}] opening review ${review.id} for customer photos: ${review.link}`);
    await page.goto(review.link, { waitUntil: "domcontentloaded", timeout: 25_000 });
    await settle(page);

    if (page.isClosed()) return { status: "closed", urls: [] };

    let gate = await detectStorefrontGate(page);
    if (gate === "captcha") {
      await dumpDebug(page, mpDumpDir, `review-${review.id}-captcha`);
      return { status: "captcha", urls: [] };
    }

    if (gate === "signin" || gate === "loading") {
      let host = review.link;
      try { host = new URL(review.link).host; } catch (_) {}
      log(
        `[reviews:${countryCode}] sign-in required on ${host} to view review photos — ` +
        `please sign in via the browser window (waiting up to 5 min)…`
      );
      let signedIn = false;
      let consecutiveNonReviewOk = 0;
      for (let attempt = 0; attempt < 150; attempt++) {
        if (page.isClosed()) return { status: "closed", urls: [] };
        await page.waitForTimeout(2000).catch(() => {});
        if (page.isClosed()) return { status: "closed", urls: [] };

        gate = await detectStorefrontGate(page);
        if (gate === "captcha") {
          await dumpDebug(page, mpDumpDir, `review-${review.id}-captcha`);
          return { status: "captcha", urls: [] };
        }
        if (gate === "ok") {
          const pathNow = urlPathname(page.url());
          if (pathNow.includes("/gp/customer-reviews/")) {
            signedIn = true;
            break;
          }
          // Landed on a non-auth Amazon page (e.g. storefront home); wait 2 consecutive
          // checks so we don't interrupt a mid-login redirect to password/MFA.
          consecutiveNonReviewOk++;
          if (consecutiveNonReviewOk >= 2) {
            signedIn = true;
            break;
          }
        } else {
          consecutiveNonReviewOk = 0;
        }
      }
      if (!signedIn) {
        await dumpDebug(page, mpDumpDir, `review-${review.id}-signin`);
        return { status: "signin_timeout", urls: [] };
      }
      if (!urlPathname(page.url()).includes("/gp/customer-reviews/")) {
        await page.goto(review.link, { waitUntil: "domcontentloaded", timeout: 25_000 }).catch(() => {});
      }
      await settle(page);
      gate = await detectStorefrontGate(page);
      if (gate === "captcha") {
        await dumpDebug(page, mpDumpDir, `review-${review.id}-captcha`);
        return { status: "captcha", urls: [] };
      }
      if (gate !== "ok") {
        await dumpDebug(page, mpDumpDir, `review-${review.id}-signin`);
        return { status: "signin_timeout", urls: [] };
      }
    }

    // Wait briefly for customer review tiles or review card to render
    await page
      .locator(
        '[data-hook="review-image-tile"], [data-hook="ReviewMediaList"] img, ' +
        '.review-image-tile-section img, [data-hook="review"]'
      )
      .first()
      .waitFor({ state: "visible", timeout: 8000 })
      .catch(() => {});

    await dumpDebug(page, mpDumpDir, `review-${review.id}`);

    // Extract product thumbnail image stem so we never confuse the product image with a customer photo
    const productStemMatch = (review.imageUrl || "").match(/\/images\/I\/([^./_]+)/i);
    const productStem = productStemMatch?.[1] ?? "";

    const urls = await page.evaluate(
      ({ reviewId, excludeStem }: { reviewId: string; excludeStem: string }) => {
        if (typeof (window as any).__name !== "function") {
          (window as any).__name = (f: any) => f;
        }

        const exactCard =
          document.getElementById(`customer_review-${reviewId}`) ||
          document.getElementById(reviewId) ||
          document.querySelector('[data-hook="review"]');

        const selectors = [
          '[data-hook="review-image-tile"]',
          '.review-image-tile-section img',
          '.review-image-tile img',
          'img.review-image-tile',
          '.review-image-container img',
          '.cr-lightbox-image-thumbnail img',
          'img[alt*="Customer image" i]',
          'img[alt*="Review image" i]',
        ];

        const imgs = new Set<HTMLImageElement>();
        const collectFrom = (scope: ParentNode) => {
          for (const sel of selectors) {
            scope.querySelectorAll(sel).forEach((el) => {
              if (el.tagName === "IMG") {
                imgs.add(el as HTMLImageElement);
              } else {
                el.querySelectorAll("img").forEach((child) => imgs.add(child as HTMLImageElement));
              }
            });
          }
        };

        if (exactCard) collectFrom(exactCard);
        if (imgs.size === 0) collectFrom(document);

        const result: string[] = [];
        const seen = new Set<string>();

        for (const img of imgs) {
          const raw =
            img.getAttribute("data-old-hires") ||
            img.getAttribute("data-src") ||
            img.getAttribute("src") ||
            "";
          if (!raw || !/^https?:\/\//i.test(raw)) continue;
          if (!raw.includes("/images/I/")) continue;

          // Exclude the product thumbnail itself
          if (excludeStem && raw.includes(`/images/I/${excludeStem}`)) continue;

          // Convert Amazon thumbnail URL (e.g. ._SY88.jpg / ._SY88_.jpg / ._AC_US100_.jpg) to full resolution
          const hiRes = raw.replace(/\._[^/.]+(\.[a-z0-9]+)$/i, "$1");
          if (!seen.has(hiRes)) {
            seen.add(hiRes);
            result.push(hiRes);
          }
        }

        return result;
      },
      { reviewId: review.id, excludeStem: productStem }
    );

    return { status: "ok", urls };
  } catch (e) {
    const msg = (e as Error).message ?? String(e);
    if (/has been closed|Target (page|browser).*closed|browser has been closed/i.test(msg)) {
      return { status: "closed", urls: [] };
    }
    log(`[reviews:${countryCode}] error fetching photos for ${review.id}: ${msg}`);
    return { status: "error", urls: [] };
  }
}
