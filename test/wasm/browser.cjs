const { chromium } = require('playwright-core');
const assert = require('node:assert/strict');

(async () => {
  assert.ok(process.env.FIXTURE_SPKI, 'fixture certificate pin required');
  const browser = await chromium.launch({
    headless: true,
    executablePath: process.env.BROWSER_BIN || undefined,
    args: ['--no-sandbox', '--ignore-certificate-errors-spki-list=' + process.env.FIXTURE_SPKI],
  });
  try {
    const page = await browser.newPage();
    page.on('requestfailed', request => console.error('request failed:', request.url(), request.failure()));
    const tag = process.env.DUCKDB_TAG;
    const arch = process.env.WASM_ARCH;
    await page.goto(`http://localhost:8000/fixture.html?tag=${tag}&arch=${arch}`);
    const result = await page.evaluate(() => window.runFixture());
    assert.equal(result.version, tag);
    assert.equal(result.platform, arch);
    assert.equal(result.match, 'fixture');
    assert.equal(result.sibling, 0);
    assert.equal(result.redacted, true);
    assert.equal(result.denied, true);
    assert.equal(result.totals.s3, 42);
    if (!tag.startsWith('v1.5.')) {
      assert.equal(result.totals.cos, 42);
      assert.equal(result.totals.cosn, 42);
    }
    console.log(result);
  } finally {
    await browser.close();
  }
})().catch(error => { console.error(error); process.exitCode = 1; });
