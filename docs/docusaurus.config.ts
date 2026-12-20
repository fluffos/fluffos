import { themes as prismThemes } from 'prism-react-renderer';
import type { Config } from '@docusaurus/types';
import type * as Preset from '@docusaurus/preset-classic';
import { createRequire } from 'node:module';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const require = createRequire(import.meta.url);
const lpcSyntaxPlugin = require('../tools/lpc-syntax/docusaurus-plugin.cjs');

const siteUrl = 'https://www.fluffos.info';
const docsDir = path.dirname(fileURLToPath(import.meta.url));
const zhDocsDir = path.join(
  docsDir,
  'i18n/zh-CN/docusaurus-plugin-content-docs/current',
);

function normalizeRoute(route: string): string {
  if (!route || route === '/') return '/';
  return `/${route.replace(/^\/+|\/+$/g, '')}/`;
}

function docRouteFromFile(rootDir: string, filePath: string): string {
  const rel = path.relative(rootDir, filePath).split(path.sep).join('/');
  const text = fs.readFileSync(filePath, 'utf8');
  if (text.startsWith('---')) {
    const endIdx = text.indexOf('\n---', 3);
    if (endIdx !== -1) {
      const fm = text.slice(3, endIdx);
      const slugMatch = fm.match(/^slug:\s*(.+)$/m);
      if (slugMatch) {
        return normalizeRoute(slugMatch[1].trim().replace(/^['"]|['"]$/g, ''));
      }
    }
  }
  const noExt = rel.replace(/\.mdx?$/i, '');
  const stripped = noExt.replace(/(^|\/)(index|README)$/i, '');
  return normalizeRoute(stripped);
}

function collectMarkdownFiles(
  rootDir: string,
  skipTopDirs: Set<string>,
  skipRootFiles: Set<string>,
): string[] {
  const out: string[] = [];
  if (!fs.existsSync(rootDir)) return out;
  const walk = (dir: string, isRoot: boolean) => {
    for (const ent of fs.readdirSync(dir, { withFileTypes: true })) {
      if (ent.isDirectory()) {
        if (isRoot && skipTopDirs.has(ent.name)) continue;
        walk(path.join(dir, ent.name), false);
      } else if (/\.(md|mdx)$/i.test(ent.name)) {
        if (isRoot && skipRootFiles.has(ent.name)) continue;
        out.push(path.join(dir, ent.name));
      }
    }
  };
  walk(rootDir, true);
  return out;
}

const enDocFiles = collectMarkdownFiles(
  docsDir,
  new Set(['node_modules', 'build', '.docusaurus', 'i18n', 'archive', 'static', 'src']),
  new Set(['CLAUDE.md', 'README.md']),
);
const allEnDocRoutes = new Set(
  enDocFiles.map((f) => docRouteFromFile(docsDir, f)),
);
const translatedZhDocRoutes = new Set<string>();
for (const f of collectMarkdownFiles(zhDocsDir, new Set(), new Set())) {
  const text = fs.readFileSync(f, 'utf8');
  const cjkCount = (text.match(/[\u4e00-\u9fff]/g) || []).length;
  if (cjkCount >= 5) {
    translatedZhDocRoutes.add(docRouteFromFile(zhDocsDir, f));
  }
}
const untranslatedZhDocRoutes = new Set(
  [...allEnDocRoutes].filter((r) => !translatedZhDocRoutes.has(r)),
);
const efunCategories = new Set(
  fs
    .readdirSync(path.join(docsDir, 'efun'), { withFileTypes: true })
    .filter((d) => d.isDirectory())
    .map((d) => d.name),
);

const jsonLd = {
  '@context': 'https://schema.org',
  '@graph': [
    {
      '@type': 'Organization',
      '@id': `${siteUrl}/#org`,
      name: 'FluffOS',
      url: siteUrl,
      logo: `${siteUrl}/img/favicon.svg`,
      sameAs: [
        'https://github.com/fluffos',
        'https://github.com/fluffos/fluffos',
        'https://mudlibs.fluffos.info',
      ],
    },
    {
      '@type': 'WebSite',
      '@id': `${siteUrl}/#website`,
      url: siteUrl,
      name: 'FluffOS',
      alternateName: [
        'FluffOS Docs',
        'MudOS',
        'MudOS successor',
        'LPMUD',
        'LPMud',
        'LPC',
        'LPC language',
      ],
      description:
        'Documentation for FluffOS, the actively maintained MudOS successor: an LPMUD driver with an LPC compiler and VM.',
      publisher: { '@id': `${siteUrl}/#org` },
      inLanguage: ['en', 'zh-CN'],
    },
    {
      '@type': 'SoftwareApplication',
      name: 'FluffOS',
      alternateName: ['MudOS', 'FluffOS LPMUD driver'],
      applicationCategory: 'GameEngine',
      operatingSystem: 'Linux, macOS, Windows, WebAssembly',
      programmingLanguage: ['LPC', 'C++'],
      url: siteUrl,
      downloadUrl: 'https://github.com/fluffos/fluffos',
      softwareHelp: `${siteUrl}/lpmud/`,
      license: `${siteUrl}/license/`,
      isAccessibleForFree: true,
      offers: { '@type': 'Offer', price: '0', priceCurrency: 'USD' },
      description:
        'Actively maintained MudOS successor. LPMUD driver: LPC compiler, virtual machine, Telnet, WebSocket, and TLS.',
    },
    {
      '@type': 'FAQPage',
      '@id': `${siteUrl}/lpmud/#faq`,
      url: `${siteUrl}/lpmud/`,
      mainEntity: [
        {
          '@type': 'Question',
          name: 'What is MudOS?',
          acceptedAnswer: {
            '@type': 'Answer',
            text: 'MudOS is an LPMUD driver (LPC compiler and virtual machine) from the 1990s. It is no longer maintained. FluffOS is the actively maintained MudOS successor and runs existing MudOS mudlibs.',
          },
        },
        {
          '@type': 'Question',
          name: 'What is LPMUD?',
          acceptedAnswer: {
            '@type': 'Answer',
            text: 'LPMUD (also spelled LPMud) is a multiplayer text-world architecture that splits the game (the mudlib, written in LPC) from the engine (the driver). FluffOS is a current LPMUD driver.',
          },
        },
        {
          '@type': 'Question',
          name: 'What is LPC?',
          acceptedAnswer: {
            '@type': 'Answer',
            text: 'LPC (Lars Pensjö C) is the object-oriented, C-like language used to write LPMUD games. FluffOS compiles and runs LPC. It is not C, Pike, or a general-purpose compiler.',
          },
        },
        {
          '@type': 'Question',
          name: 'Is FluffOS compatible with MudOS?',
          acceptedAnswer: {
            '@type': 'Answer',
            text: 'Yes. FluffOS is backward-compatible with MudOS mudlibs. Use current master, not the unsupported v2017 branch.',
          },
        },
      ],
    },
  ],
};

const config: Config = {
  title: 'FluffOS',
  tagline: 'MudOS successor · LPMUD driver · LPC language',
  favicon: 'img/favicon.svg',
  url: siteUrl,
  baseUrl: '/',
  trailingSlash: true,
  organizationName: 'fluffos',
  projectName: 'fluffos',
  onBrokenLinks: 'throw',
  headTags: [
    {
      tagName: 'script',
      attributes: { type: 'application/ld+json' },
      innerHTML: JSON.stringify(jsonLd),
    },
    {
      tagName: 'link',
      attributes: {
        rel: 'alternate',
        type: 'text/plain',
        title: 'llms.txt',
        href: `${siteUrl}/llms.txt`,
      },
    },
  ],

  future: {
    // Needed for faster.ssgWorkerThreads; do not set v4: true (that
    // turns off MDX v1 compat, which this corpus still needs).
    v4: { removeLegacyPostBuildHeadAttribute: true },
    faster: true,
  },

  i18n: {
    defaultLocale: 'en',
    locales: ['en', 'zh-CN'],
    localeConfigs: {
      en: { label: 'English' },
      'zh-CN': { label: '简体中文' },
    },
  },

  markdown: {
    // treat .md files as standard Markdown (not MDX) so existing docs don't need conversion
    format: 'detect',
    mermaid: true,
    hooks: {
      onBrokenMarkdownLinks: 'warn',
    },
  },

  presets: [
    [
      'classic',
      {
        docs: {
          sidebarPath: './sidebars.ts',
          path: '.',
          routeBasePath: '/',
          editUrl: 'https://github.com/fluffos/fluffos/edit/master/docs/',
          showLastUpdateTime: true,
          showLastUpdateAuthor: true,
          // ```c fences on language / efun / apply pages are LPC, not C.
          // Real C stays ```c under docs/driver/. LPC on build-wasm and
          // new pages should use ```lpc. Use ```cpp for C samples
          // elsewhere (see concepts/general/lpc.md).
          remarkPlugins: [lpcSyntaxPlugin],
          exclude: [
            '**/node_modules/**',
            '**/archive/**',
            // the docs source dir is the site dir itself, so keep the
            // translated corpus (i18n/) out of the default-locale glob
            'i18n/**',
            'CLAUDE.md',
            'README.md',
          ],
        },
        blog: false,
        sitemap: {
          lastmod: 'datetime',
          changefreq: 'weekly',
          priority: 0.5,
          filename: 'sitemap.xml',
          createSitemapItems: async (params) => {
            const { defaultCreateSitemapItems, ...rest } = params;
            const items = (await defaultCreateSitemapItems(rest)).filter((item) => {
              const u = item.url.replace(/\/$/, '') || siteUrl;
              if (u === `${siteUrl}/search` || u === `${siteUrl}/zh-CN/search`) {
                return false;
              }
              if (item.url.startsWith(`${siteUrl}/zh-CN/`)) {
                const rel = normalizeRoute(
                  item.url.slice(`${siteUrl}/zh-CN/`.length),
                );
                if (untranslatedZhDocRoutes.has(rel)) {
                  return false;
                }
              }
              return true;
            });
            const bump = (path: string, priority: number) => {
              for (const item of items) {
                const u = item.url.replace(/\/$/, '') || siteUrl;
                if (u === `${siteUrl}${path}` || u === `${siteUrl}/zh-CN${path}`) {
                  item.priority = priority;
                  item.changefreq = 'weekly';
                }
              }
            };
            bump('', 1);
            bump('/lpmud', 0.9);
            bump('/mudos-migration', 0.85);
            bump('/lpc', 0.9);
            bump('/start', 0.8);
            bump('/efun', 0.7);
            bump('/apply', 0.7);
            return items;
          },
        },
        gtag: {
          trackingID: 'G-DZL36HE5PY',
          anonymizeIP: true,
        },
        theme: {
          customCss: './src/css/custom.css',
        },
      } satisfies Preset.Options,
    ],
  ],

  plugins: [
    [
      '@docusaurus/plugin-client-redirects',
      {
        // Jekyll / VitePress leftover: /build.html → /build
        fromExtensions: ['html'],
        // Alias → canonical. createRedirects also emits /zh-CN/… variants
        // so locale-prefixed bookmarks stay in zh-CN.
        createRedirects(existingPath: string) {
          const aliases: Record<string, string[]> = {
            '/llm': ['/llms'],
            '/start': ['/getting-started'],
            '/mudlib-agents': ['/agents'],
            '/build': ['/build_v2017', '/build/build'],
            '/bug': ['/reporting-bugs'],
            '/lpc/dev-environment': ['/dev-environment', '/dev-setup'],
            '/lpmud': [
              '/mudos',
              '/lpmud-driver',
              '/lp-mud',
              '/lpc-language',
              '/what-is-lpc',
              '/what-is-mudos',
            ],
            '/mudos-migration': [
              '/driver-comparison',
              '/fluffos-vs-mudos',
              '/migrate-from-mudos',
            ],
            '/concepts/general/fluffos_driver': ['/concepts/general/MudOSdriver'],
            '/stdlib/db/database': ['/stdlib/db/database_zh'],
            '/driver/ffi': ['/driver/ffi-plan'],
            '/lpc/preprocessor': ['/lpc/preprocessor/README'],
            '/efun/internals/check_memory': ['/efun/general/check_memory'],
            '/efun/interactive/act_mxp': ['/efun/general/act_mxp'],
            '/efun/parsing/parse_add_synonym': ['/efun/general/parse_add_synonym'],
            '/efun/parsing/parse_remove': ['/efun/general/parse_remove'],
            '/efun/system/shallow_inherit_list': ['/efun/general/shallow_inherit_list'],
            '/efun/interactive/start_request_term_type': [
              '/efun/general/start_request_term_type',
            ],
            '/efun/internals': [
              '/efun/internals/dump_socket_status',
              '/efun/internals/opcprof',
              '/efun/internals/swap',
            ],
            '/efun/system': ['/efun/system/errorp'],
          };
          const localePrefix = existingPath.startsWith('/zh-CN/')
            ? '/zh-CN'
            : '';
          const rawUnprefixed = localePrefix
            ? existingPath.slice(localePrefix.length)
            : existingPath;
          const unprefixed = rawUnprefixed.replace(/\/$/, '') || '/';
          const redirects: string[] = [];
          const extra = aliases[unprefixed];
          if (extra) {
            for (const from of extra) {
              redirects.push(localePrefix + from, `${localePrefix}${from}.html`);
            }
          }
          // Pre-categorized flat efun paths (/efun/<name>.html and
          // /zh-CN/efun/<name>.html -> /.../efun/<category>/<name>/).
          const efunMatch = unprefixed.match(/^\/efun\/([^/]+)\/([^/]+)$/);
          if (efunMatch) {
            const [, category, name] = efunMatch;
            // `hash` exists in both crypto/ and strings/; keep crypto/ as target.
            // Category names (ed, functions, interactive, objects) already own /efun/<name>{/,.html}.
            if ((name !== 'hash' || category === 'crypto') && !efunCategories.has(name)) {
              redirects.push(`${localePrefix}/efun/${name}`, `${localePrefix}/efun/${name}.html`);
            }
          }
          return redirects.length > 0 ? redirects : undefined;
        },
      },
    ],
    function zhUntranslatedCanonicalPlugin() {
      return {
        name: 'zh-untranslated-canonical',
        async postBuild({ outDir, routesPaths }) {
          const isZhBuild =
            path.basename(outDir) === 'zh-CN' ||
            routesPaths.some((r: string) => r.startsWith('/zh-CN/'));
          if (!isZhBuild) return;
          for (const rel of untranslatedZhDocRoutes) {
            const htmlFile = path.join(
              outDir,
              rel.replace(/^\/+/, ''),
              'index.html',
            );
            if (!fs.existsSync(htmlFile)) continue;
            const zhUrl = `${siteUrl}/zh-CN${rel}`;
            const enUrl = `${siteUrl}${rel}`;
            const orig = fs.readFileSync(htmlFile, 'utf8');
            const updated = orig.replace(/<link\b[^>]*>/gi, (tag) => {
              if (/\bhreflang=["']?zh-CN["']?/i.test(tag)) {
                return '';
              }
              if (/\brel=["']?canonical["']?/i.test(tag) && tag.includes(zhUrl)) {
                return tag.replace(zhUrl, enUrl);
              }
              return tag;
            });
            if (updated !== orig) {
              fs.writeFileSync(htmlFile, updated, 'utf8');
            }
          }
        },
      };
    },
    'docusaurus-plugin-image-zoom',
  ],

  themes: [
    '@docusaurus/theme-mermaid',
    [
      '@easyops-cn/docusaurus-search-local',
      {
        // offline/local search — no external service required
        hashed: true,
        indexBlog: false,
        // docs live in this directory and are served from the site root
        docsDir: '.',
        docsRouteBasePath: '/',
        // English docs plus the zh-CN pages
        language: ['en', 'zh'],
        highlightSearchTermsOnTargetPage: true,
        explicitSearchResultPath: true,
      },
    ],
  ],

  themeConfig: {
    image: 'img/og.png',
    metadata: [
      {
        name: 'description',
        content:
          'FluffOS is the actively maintained MudOS successor: an LPMUD driver with an LPC compiler and VM. Language reference, efuns, mudlibs, and how to boot a game.',
      },
      {
        name: 'keywords',
        content:
          'FluffOS, MudOS, LPMUD, LPMud, LPC, LPC language, LPMUD driver, MudOS successor, Lars Pensjö C, mudlib',
      },
      { name: 'twitter:card', content: 'summary_large_image' },
      { property: 'og:type', content: 'website' },
      { property: 'og:site_name', content: 'FluffOS' },
    ],
    mermaid: {
      theme: { light: 'neutral', dark: 'dark' },
    },
    zoom: {
      selector: '.markdown :not(em) > img',
      background: {
        light: 'rgb(255, 255, 255)',
        dark: 'rgb(26, 35, 50)',
      },
    },
    navbar: {
      title: 'FluffOS',
      logo: {
        alt: 'FluffOS',
        src: 'img/favicon.svg',
        width: 32,
        height: 32,
      },
      items: [
        { to: '/start', label: 'Start', position: 'left' },
        { to: '/llm', label: 'LLM', position: 'left' },
        { to: '/lpc/', label: 'LPC', position: 'left' },
        { to: '/efun/', label: 'Efuns', position: 'left' },
        { to: '/ecosystem', label: 'Ecosystem', position: 'left' },
        {
          href: 'https://mudlibs.fluffos.info/',
          label: 'Mudlibs',
          position: 'left',
        },
        {
          type: 'docSidebar',
          sidebarId: 'docs',
          position: 'left',
          label: 'Docs',
        },
        {
          type: 'localeDropdown',
          position: 'right',
        },
        {
          href: 'https://github.com/fluffos/fluffos',
          label: 'GitHub',
          position: 'right',
        },
      ],
    },
    footer: {
      style: 'dark',
      links: [
        {
          title: 'Start',
          items: [
            { label: 'From zero to a running mud', to: '/start' },
            {
              label: 'Play mudlibs in browser',
              href: 'https://mudlibs.fluffos.info/',
            },
            { label: 'LLM onboarding', to: '/llm' },
            { label: 'Mudlib AGENTS.md', to: '/mudlib-agents' },
            { label: 'Dev environment', to: '/lpc/dev-environment' },
            { label: 'Build from Source', to: '/build' },
            { label: 'Troubleshooting', to: '/bug' },
          ],
        },
        {
          title: 'Reference',
          items: [
            { label: 'MudOS, LPMUD, LPC', to: '/lpmud' },
            { label: 'LPC', to: '/lpc/' },
            { label: 'Efuns', to: '/efun/' },
            { label: 'Applies', to: '/apply/' },
            { label: 'Ecosystem', to: '/ecosystem' },
          ],
        },
        {
          title: 'Community',
          items: [
            { label: 'GitHub org', href: 'https://github.com/fluffos' },
            { label: 'Driver repo', href: 'https://github.com/fluffos/fluffos' },
            { label: 'Releases', href: 'https://github.com/fluffos/fluffos/releases' },
            { label: 'Discussions', href: 'https://github.com/fluffos/fluffos/discussions' },
            { label: 'License', to: '/license' },
          ],
        },
      ],
      copyright: `Copyright © ${new Date().getFullYear()} FluffOS Contributors.`,
    },
    prism: {
      theme: prismThemes.github,
      darkTheme: prismThemes.dracula,
      additionalLanguages: ['c', 'cpp', 'bash', 'json', 'cmake', 'ini', 'diff'],
    },
    // mermaid + image-zoom keys are not on Preset.ThemeConfig
  } as Preset.ThemeConfig,
};

export default config;
