import hljs from 'highlight.js/lib/core';
import bash from 'highlight.js/lib/languages/bash';
import c from 'highlight.js/lib/languages/c';
import cpp from 'highlight.js/lib/languages/cpp';
import css from 'highlight.js/lib/languages/css';
import diff from 'highlight.js/lib/languages/diff';
import go from 'highlight.js/lib/languages/go';
import java from 'highlight.js/lib/languages/java';
import javascript from 'highlight.js/lib/languages/javascript';
import json from 'highlight.js/lib/languages/json';
import kotlin from 'highlight.js/lib/languages/kotlin';
import markdown from 'highlight.js/lib/languages/markdown';
import perl from 'highlight.js/lib/languages/perl';
import php from 'highlight.js/lib/languages/php';
import python from 'highlight.js/lib/languages/python';
import ruby from 'highlight.js/lib/languages/ruby';
import rust from 'highlight.js/lib/languages/rust';
import scala from 'highlight.js/lib/languages/scala';
import sql from 'highlight.js/lib/languages/sql';
import swift from 'highlight.js/lib/languages/swift';
import typescript from 'highlight.js/lib/languages/typescript';
import xml from 'highlight.js/lib/languages/xml';
import yaml from 'highlight.js/lib/languages/yaml';

hljs.registerLanguage('bash', bash);
hljs.registerLanguage('c', c);
hljs.registerLanguage('cpp', cpp);
hljs.registerLanguage('css', css);
hljs.registerLanguage('diff', diff);
hljs.registerLanguage('go', go);
hljs.registerLanguage('java', java);
hljs.registerLanguage('javascript', javascript);
hljs.registerLanguage('json', json);
hljs.registerLanguage('kotlin', kotlin);
hljs.registerLanguage('markdown', markdown);
hljs.registerLanguage('python', python);
hljs.registerLanguage('ruby', ruby);
hljs.registerLanguage('rust', rust);
hljs.registerLanguage('scala', scala);
hljs.registerLanguage('sql', sql);
hljs.registerLanguage('swift', swift);
hljs.registerLanguage('typescript', typescript);
hljs.registerLanguage('xml', xml);
hljs.registerLanguage('yaml', yaml);
hljs.registerLanguage('perl', perl);
hljs.registerLanguage('php', php);

const ALIASES: Record<string, string> = {
  js: 'javascript',
  jsx: 'javascript',
  node: 'javascript',
  ts: 'typescript',
  tsx: 'typescript',
  py: 'python',
  python3: 'python',
  sh: 'bash',
  shell: 'bash',
  zsh: 'bash',
  console: 'bash',
  yml: 'yaml',
  md: 'markdown',
  'c++': 'cpp',
  cc: 'cpp',
  cxx: 'cpp',
  htm: 'xml',
  html: 'xml',
  svg: 'xml',
  vue: 'xml',
  rs: 'rust',
  kt: 'kotlin',
  kts: 'kotlin',
  rb: 'ruby',
  pl: 'perl',
  php: 'php',
  swift: 'swift',
  scss: 'css',
  less: 'css',
  postgres: 'sql',
  postgresql: 'sql',
  mysql: 'sql',
  sqlite: 'sql',
  patch: 'diff',
  text: 'plaintext',
  txt: 'plaintext',
  plaintext: 'plaintext',
};

const EXTENSIONS: Record<string, string> = {
  bash: 'sh',
  c: 'c',
  cpp: 'cpp',
  css: 'css',
  diff: 'diff',
  plaintext: 'txt',
  go: 'go',
  java: 'java',
  javascript: 'js',
  json: 'json',
  kotlin: 'kt',
  markdown: 'md',
  perl: 'pl',
  php: 'php',
  python: 'py',
  ruby: 'rb',
  rust: 'rs',
  scala: 'scala',
  sql: 'sql',
  swift: 'swift',
  typescript: 'ts',
  xml: 'html',
  yaml: 'yml',
};

export interface ResolvedCodeLang {
  canonical: string;
  label: string;
  extension: string;
  supported: boolean;
}

export function resolveCodeLanguage(raw: string): ResolvedCodeLang {
  const lower = raw.trim().toLowerCase();
  const canonical = ALIASES[lower] ?? lower;
  if (canonical && hljs.getLanguage(canonical)) {
    return {
      canonical,
      label: canonical,
      extension: EXTENSIONS[canonical] ?? 'txt',
      supported: true,
    };
  }
  return {
    canonical,
    label: canonical || 'text',
    extension: EXTENSIONS[canonical] ?? 'txt',
    supported: false,
  };
}

function escapeHtml(value: string): string {
  return value
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;');
}

function highlightHtml(code: string, lang: ResolvedCodeLang): string {
  if (!lang.supported) return escapeHtml(code);
  try {
    return hljs.highlight(code, { language: lang.canonical, ignoreIllegals: true }).value;
  } catch {
    return escapeHtml(code);
  }
}

/** Split highlight.js HTML into balanced per-line HTML fragments. */
function splitHighlightedLines(html: string): string[] {
  const lines: string[] = [];
  const openTags: string[] = [];
  let current = '';
  let i = 0;
  while (i < html.length) {
    const ch = html[i];
    if (ch === '<') {
      const end = html.indexOf('>', i);
      if (end === -1) {
        current += html.slice(i);
        break;
      }
      const tag = html.slice(i, end + 1);
      if (tag.startsWith('</span')) {
        openTags.pop();
        current += tag;
      } else if (tag.startsWith('<span')) {
        openTags.push(tag);
        current += tag;
      } else {
        current += tag;
      }
      i = end + 1;
      continue;
    }
    if (ch === '\n') {
      for (let k = openTags.length - 1; k >= 0; k--) {
        current += '</span>';
      }
      lines.push(current);
      current = openTags.join('');
      i += 1;
      continue;
    }
    const nextLt = html.indexOf('<', i);
    const nextNl = html.indexOf('\n', i);
    let next = html.length;
    if (nextLt !== -1) next = Math.min(next, nextLt);
    if (nextNl !== -1) next = Math.min(next, nextNl);
    current += html.slice(i, next);
    i = next;
  }
  lines.push(current);
  return lines;
}

export function highlightCodeLines(code: string, lang: ResolvedCodeLang): string[] | null {
  if (!lang.supported || lang.canonical === 'diff') return null;
  const html = highlightHtml(code, lang);
  return splitHighlightedLines(html);
}

export function diffLineClass(line: string): string {
  if (line.startsWith('+++') || line.startsWith('---')) return 'md-code-diff-meta';
  if (line.startsWith('@@')) return 'md-code-diff-hunk';
  if (line.startsWith('+')) return 'md-code-diff-add';
  if (line.startsWith('-')) return 'md-code-diff-remove';
  if (line.startsWith('diff ') || line.startsWith('index ')) return 'md-code-diff-meta';
  return '';
}
