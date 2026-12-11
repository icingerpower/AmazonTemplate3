# Memory Index

- [Startup latency and RAM optimizations](project_startup_performance.md) — lazy `MainWindow` tabs, streaming `AmazonDataCache`, removed `Pricing::Listing::raw`, lazy `PaneStore` pixmaps, resident `QSettings`, and cached D-Bus secret lookups
- [GSPR manufacturer parser and country mapping](project_gspr.md) — bare email detection, "Email address:" label collision fix, cache v4, and country aliases
- [Middle East marketplaces (SA and AE)](project_middle_east_marketplaces.md) — `Region::MiddleEast` under EU Merchant Token, isolated FBA pools, EU-only GSPR, AED/SAR USD-peg rates, EU sizing, and Arabic/English bilingual A+ & listing handling
- [Sales pane and monthly order counts](project_sales.md) — marketplace factory sales capability, Amazon storefront/Temu store rows, UTC month boundaries, API count semantics, and offline tests

- [Template title translation](project_title_translation.md) — English inch/cm measurements, protected variation suffixes, versioned cache and offline tests

- [Pricing editor and shared cache](project_pricing_editor.md) — implemented display modes, local-currency proposals, shared cache, zero-sales rule, and validation

- [Amazon SP-API auth lessons](project_spapi_auth.md) — LWA only (no SigV4 since 2023-10-02); refresh tokens must be regenerated after adding app roles; MCF needs the "Amazon Fulfillment" role (no "Multi-Channel Fulfillment" role exists)
- [A+ content upload API lessons](project_aplus_api_lessons.md) — 11 hard-won rules: NA-only Uploads API, S3 form-body params, EBC not EMC, child ASINs only, no em-dashes, decorator pitfalls, module structure
- [PaneStore categories and persistence](project_panestore.md) — stores/{marketplaceId}.json; duplicate category placements, independent ordering, and offline regression tests
- [Temu API lessons](project_temu_api.md) — working endpoints, MD5 signing, goodsSearchType/skuSearchType required as int, per-SKU stock via sku.list.query types 2+3, stock.edit is diff-based
- [No autonomous commits](feedback_no_commit.md) — never commit without explicit user permission; at most ask
- [Octopia fulfillment plan](project_octopia_plan.md) — inventory + shipping will later also come from Octopia; keep marketplace sync code source-agnostic
- [FBA inventory data lessons](project_fba_data.md) — MYI report lags + FATAL quota; live Inventory API fresher; Amazon Qty = fulfillable + FC transfer
- [Variation fix lessons](project_variation_fix_lessons.md) — schema-driven attrs per actual productType (size vs apparel_size), feed can't delete (direct PATCH can), regional size systems, English enums, BE=fr_BE only
- [CLI runPrompt crash](project_cli_runprompt_crash.md) — never co_await AbstractCli::runPrompt() (SIGSEGV); use runPromptAsync→QFuture bridge; keep fire-and-forget Tasks in a member
- [AI CLI output parsing](project_aicli_output_parsing.md) — extractTextFromOutput() is stream-json-only (translation args); for runPrompt/runPromptAsync use CliRunResult.output directly
- [Case auto-reply worker](project_case_worker.md) — Seller Central case replies via Playwright Node worker (no SP-API); draft-first, per-prompt autoSend default off; Qt PaneCases side still TODO
- [Discount feature](project_discount_feature.md) — PaneDiscount; SP-API has no coupon/deal API (only scheduled discounted_price); inventory age = GET_FBA_INVENTORY_PLANNING_DATA; shared ProgressDialog helper
- [OpenAi2 callbacks must not throw](project_openai_callback_no_throw.md) — throwing from onLastError/validate/apply runs in a QNetworkReply slot → std::terminate; log + return true; failures surface as ExceptionOpenAiError via the coroutine future
- [/resume all-projects hang](project_resume_picker.md) — Ctrl+A picker hangs at >1000 project dirs (per-ASIN CLI runs create them); archived to projects-archive-20260802; regrows with scripts
- [QSettings custom QDataStream metatypes (`types.h`)](project_qsettings_types_metatype.md) — every CLI/binary touching `mandatoryFieldIds.ini` or folder `settings.ini` MUST `#include "../../common/types/types.h"` before `qRegisterMetaType<QSet<QString>>()`, otherwise Qt uses built-in `quint32` stream operators and wipes `attrMandatoryAlways`
