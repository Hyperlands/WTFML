#!/usr/bin/env python3
"""Post WTFML updates to Discord as embeds. Standard library only, run by .github/workflows/discord.yml.
The formats (English dev digests, bilingual release notes) are in docs/dev/RELEASE_NOTES.md.

  discord_post.py digest FILE...   check, then post English dev digests (.github/discord/YYYY-MM-DD.md)
  discord_post.py check FILE...    only check digests (CI repo-rules)
  discord_post.py release          check, then post the "## English" half of the release in $GITHUB_EVENT_PATH
  discord_post.py selftest         check the parser, the format rules and the Discord size limits
  add --dry-run to print the payload instead of posting
"""
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request

COLOR = 0x6C68BC
REPO = os.environ.get('GITHUB_REPOSITORY', 'Hyperlands/WTFML')
SHA = os.environ.get('GITHUB_SHA', 'dev')
ICON = f'https://raw.githubusercontent.com/{REPO}/{SHA}/assets/app/wtfml-256.png'
# Discord limits: title 256, description 4096, field name 256, value 1024, 25 fields, 6000 per message.
FIELD_MAX, DESC_MAX, MSG_MAX, FIELDS_MAX = 1024, 4096, 5800, 25
DIGEST_NAME = re.compile(r'\d{4}-\d{2}-\d{2}(-\d+)?\.md$')
CJK = re.compile(r'[　-〿㐀-鿿＀-￯]')


def linkify(text):
    return re.sub(r'(?<![\w/\[&])#(\d+)\b', rf'[#\1](https://github.com/{REPO}/issues/\1)', text)


def cut(text, n):
    return text if len(text) <= n else text[:n - 1].rstrip() + '…'


def parse(md):
    """Markdown -> (title, description, [(section, [lines])]). Empty sections are dropped."""
    title, intro, sections = '', [], []
    for raw in md.splitlines():
        line = raw.rstrip()
        m = re.match(r'(#{1,3})\s+(.*)', line)
        if m and len(m.group(1)) == 1 and not title and not sections:
            title = m.group(2).strip()
        elif m:
            sections.append((m.group(2).strip(), []))
        elif line.strip():
            bullet = re.match(r'(\s*)[-*]\s+(.*)', line)
            if bullet:
                line = ('  ◦ ' if bullet.group(1) else '• ') + bullet.group(2)
            (sections[-1][1] if sections else intro).append(linkify(line))
    return title, '\n'.join(intro), [(n, ls) for n, ls in sections if ls]


def to_fields(sections):
    """Split each section into ≤1024-char field values on line boundaries."""
    fields = []
    for name, lines in sections:
        chunk = ''
        for line in lines:
            line = cut(line, FIELD_MAX)
            if chunk and len(chunk) + 1 + len(line) > FIELD_MAX:
                fields.append({'name': cut(name, 256), 'value': chunk})
                name, chunk = '​', line
            else:
                chunk = f'{chunk}\n{line}' if chunk else line
        fields.append({'name': cut(name, 256), 'value': chunk})
    return fields


def embed_size(e):
    return sum(len(e.get(k, '')) for k in ('title', 'description')) + len(e.get('footer', {}).get('text', '')) + \
        sum(len(f['name']) + len(f['value']) for f in e.get('fields', []))


def build_messages(head, fields):
    """head = embed without fields. Returns payloads, splitting fields over extra messages if too big."""
    messages, embed = [], dict(head)
    embed['fields'] = []
    for f in fields:
        if len(embed['fields']) == FIELDS_MAX or embed_size(embed) + len(f['name']) + len(f['value']) > MSG_MAX:
            messages.append(embed)
            embed = {'color': COLOR, 'fields': []}
        embed['fields'].append(f)
    messages.append(embed)
    return [{'username': 'WTFML', 'avatar_url': ICON, 'embeds': [e], 'allowed_mentions': {'parse': []}}
            for e in messages]


def digest_messages(path, md):
    title, intro, sections = parse(md)
    date = re.match(r'(\d{4}-\d{2}-\d{2})', os.path.basename(path)).group(1)
    head = {
        'title': cut(title or f'Dev update — {date}', 256),
        'url': f'https://github.com/{REPO}/commits/dev',
        'color': COLOR,
        'description': cut(intro, DESC_MAX),
        'footer': {'text': 'From the dev branch'},
        'timestamp': f'{date}T12:00:00Z',
    }
    return build_messages(head, to_fields(sections))


def digest_problems(path, md):
    name = os.path.basename(path)
    problems = [] if DIGEST_NAME.match(name) else [f'{name}: name it YYYY-MM-DD.md (YYYY-MM-DD-2.md for a second one)']
    problems += [f'{name}:{n}: write the digest in English' for n, line in enumerate(md.splitlines(), 1)
                 if CJK.search(line)]
    if not parse(md)[2]:
        problems.append(f'{name}: needs at least one "## " section with "- " items')
    return problems


def lang_section(body, heading):
    """Text under "## <heading>", up to the next heading of the same or higher level; None if absent."""
    lines = body.splitlines()
    for i, line in enumerate(lines):
        m = re.match(rf'(#{{1,2}})\s+{heading}\s*$', line.strip(), re.I)
        if m:
            out = []
            for rest in lines[i + 1:]:
                h = re.match(r'(#{1,6})\s', rest)
                if h and len(h.group(1)) <= len(m.group(1)):
                    break
                out.append(rest)
            return '\n'.join(out)
    return None


def release_problems(body):
    return [f'release notes need a "## {h}" section with content (see docs/dev/RELEASE_NOTES.md)'
            for h in ('中文', 'English') if not (lang_section(body, h) or '').strip()]


def release_messages(release):
    _, intro, sections = parse(lang_section(release.get('body') or '', 'English') or '')
    fields = to_fields(sections)
    exe = [a for a in release.get('assets', []) if a['name'].lower().endswith('.exe')]
    sums = [a for a in release.get('assets', []) if a['name'].upper().startswith('SHA256')]
    links = [f"[{a['name']}]({a['browser_download_url']}) · {a['size'] / 1048576:.1f} MB" for a in exe]
    links += [f"[{a['name']}]({a['browser_download_url']})" for a in sums]
    fields.append({'name': 'Download', 'value': cut('\n'.join(links) or f"[Release page]({release['html_url']})",
                                                    FIELD_MAX)})
    head = {
        'title': cut(f"WTFML {release['tag_name']}" + (' (pre-release)' if release.get('prerelease') else ''), 256),
        'url': release['html_url'],
        'color': COLOR,
        'description': cut(intro, DESC_MAX),
        'footer': {'text': 'Release'},
    }
    if release.get('published_at'):
        head['timestamp'] = release['published_at']
    return build_messages(head, fields)


def fetch_release(release):
    """Re-read the release, so re-running the job after editing the notes uses the new text."""
    headers = {'Accept': 'application/vnd.github+json', 'User-Agent': 'WTFML-Discord'}
    if os.environ.get('GITHUB_TOKEN'):
        headers['Authorization'] = f"Bearer {os.environ['GITHUB_TOKEN']}"
    with urllib.request.urlopen(urllib.request.Request(release['url'], headers=headers), timeout=30) as r:
        return json.load(r)


def post(payload):
    url = os.environ.get('DISCORD_WEBHOOK_URL', '')
    if not url:
        sys.exit('DISCORD_WEBHOOK_URL is not set')
    url += ('&' if '?' in url else '?') + 'wait=true'
    data = json.dumps(payload).encode()
    headers = {'Content-Type': 'application/json', 'User-Agent': f'WTFML-Discord (https://github.com/{REPO}, 1.0)'}
    for attempt in range(3):
        try:
            with urllib.request.urlopen(urllib.request.Request(url, data, headers), timeout=30):
                return
        except urllib.error.HTTPError as e:
            body = e.read().decode(errors='replace')
            if e.code == 429 and attempt < 2:
                time.sleep(float(json.loads(body or '{}').get('retry_after', 2)) + 0.5)
                continue
            sys.exit(f'Discord returned {e.code}: {body[:500]}')


def send(messages, dry):
    for p in messages:
        if dry:
            print(json.dumps(p, ensure_ascii=False, indent=2))
        else:
            post(p)
            time.sleep(1)


def selftest():
    md = ('# Dev update — Nov 29, 2026\nIntro (#12).\n\n## New\n- Alpha (#194)\n  - nested\n\n## Empty\n\n'
          '## Fixes\n' + ''.join(f'- fix number {i} with some padding text to fill space\n' for i in range(200)))
    title, intro, sections = parse(md)
    assert title == 'Dev update — Nov 29, 2026', title
    assert intro == f'Intro ([#12](https://github.com/{REPO}/issues/12)).', intro
    assert [s[0] for s in sections] == ['New', 'Fixes'], sections
    assert sections[0][1][1] == '  ◦ nested'
    assert linkify('a/#3 [#4](x) &#5; #6') == f'a/#3 [#4](x) &#5; [#6](https://github.com/{REPO}/issues/6)'
    msgs = digest_messages('.github/discord/2026-11-29.md', md)
    assert len(msgs) > 1, 'long digest should split into several messages'
    for p in msgs:
        e = p['embeds'][0]
        assert embed_size(e) <= 6000 and len(e['fields']) <= FIELDS_MAX
        assert all(len(f['value']) <= FIELD_MAX and f['value'] for f in e['fields'])
    assert digest_problems('2026-11-29.md', md) == [] and digest_problems('2026-11-29-2.md', md) == []
    bad = digest_problems('notes.md', '# 更新\n## New\n- 中文条目\n')
    assert len(bad) == 3 and 'YYYY-MM-DD' in bad[0] and ':1:' in bad[1] and ':3:' in bad[2], bad
    assert 'at least one' in digest_problems('2026-11-30.md', 'Just text.')[0]
    assert len(release_problems('只有中文，没有分段')) == 2
    assert release_problems('## 中文\n- 甲\n## English\n') == [
        'release notes need a "## English" section with content (see docs/dev/RELEASE_NOTES.md)']
    rel = {'body': '## 中文\n### 启动\n- 更快\n\n## English\n### Launch\n- Faster\n', 'tag_name': 'v0.6.3',
           'html_url': 'https://x', 'assets': [{'name': 'W.exe', 'size': 2 * 1048576, 'browser_download_url': 'd'}]}
    e = release_messages(rel)[0]['embeds'][0]
    assert [f['name'] for f in e['fields']] == ['Launch', 'Download'], e['fields']
    assert e['fields'][1]['value'] == '[W.exe](d) · 2.0 MB'
    assert '更快' not in json.dumps(e, ensure_ascii=False) and release_problems(rel['body']) == []
    rel['body'] = '## English\n### Launch\n- Faster\n\n## 中文\n### 启动\n- 更快\n'  # English first works too
    assert '更快' not in json.dumps(release_messages(rel), ensure_ascii=False)
    print('selftest ok')


def main(argv):
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(encoding='utf-8')  # Windows consoles default to GBK
    dry = '--dry-run' in argv
    args = [a for a in argv if a != '--dry-run']
    if not args or args[0] == 'selftest':
        return selftest()
    if args[0] in ('digest', 'check'):
        digests = {}
        for f in sorted(args[1:]):
            with open(f, encoding='utf-8') as fh:
                digests[f] = fh.read()
        problems = [p for f, md in digests.items() for p in digest_problems(f, md)]
        if problems:
            sys.exit('\n'.join(f'::error::{p}' for p in problems) + '\nFormat: docs/dev/RELEASE_NOTES.md')
        if args[0] == 'check' or not digests:
            print(f'{len(digests)} digest file(s) OK.' if args[0] == 'check' else 'No new digest files.')
            return
        for f, md in digests.items():
            send(digest_messages(f, md), dry)
            if not dry:
                print(f'Posted {f}')
    elif args[0] == 'release':
        with open(os.environ['GITHUB_EVENT_PATH'], encoding='utf-8') as fh:
            release = fetch_release(json.load(fh)['release'])
        problems = release_problems(release.get('body') or '')
        if problems:
            sys.exit('\n'.join(f'::error::{p}' for p in problems) +
                     '\nNothing was posted. Edit the release notes, then re-run this job.')
        send(release_messages(release), dry)
    else:
        sys.exit(__doc__)


if __name__ == '__main__':
    main(sys.argv[1:])
