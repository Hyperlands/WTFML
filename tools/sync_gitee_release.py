#!/usr/bin/env python3
"""把 GitHub 上某个正式版的自动更新文件同步到 Gitee 的更新仓库。

启动器在中国大陆从 Gitee 取 update.json、update.json.sig 和各版补丁/zip，线路约定见
docs/features/LAUNCHER_UPDATE.md 的「加一条线路」。Gitee 的发行版附件不支持 Range，也不提供
releases/latest/download（会跳到源码归档），所以清单放在固定标签的通道发行版里，文件按版本放在
各自的发行版里。

  sync_gitee_release.py --tag v0.8.5 [--dry-run] [--prune-zips]
  sync_gitee_release.py --latest [--dry-run] [--prune-zips]

令牌从环境变量 GITEE_TOKEN 读，任何输出里都不打印。更新仓库默认取 GITEE_OWNER/GITEE_REPO，
也可以用 --gitee-repo owner/repo 指定。GitHub 公开仓库读发行版不需要令牌；给了 GITHUB_TOKEN
就带上，抬高 API 限额。

只做四件事：核对清单列出的文件、按标签补齐发行版和附件、更新通道清单、收尾匿名自检。
补丁永不删除；--prune-zips 只删更早版本发行版里的 zip。下载落在 --work-dir（默认
build/gitee-sync/<标签>），已核对过的文件不会重下。附件和本地逐字节一致时整轮不动 Gitee，
所以重跑不会在通道发行版上留出清单 404 的空档。

跨境传输不稳：连接、超时、5xx 和 429 会退避重试。上传和建发行版失败后先按名字和大小查一次，
回复丢了但实际已经成的那一次不算失败，也不会传第二遍。
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request
import uuid
from pathlib import Path

FORMAT = 1                      # 清单格式版本，写死；启动器只认 1
MAX_BYTES = 512 * 1024 * 1024   # 清单里任何文件的上限，超过就是无效清单
GITEE_ATTACH_MAX = 100 * 1024 * 1024  # Gitee 单个附件上限，超过传不上去
TAG_RE = re.compile(r'v\d+(?:\.\d+)*')
NAME_RE = re.compile(r'[A-Za-z0-9][A-Za-z0-9._-]{0,199}')   # 标签和文件名，同启动器的 isPlainName
CHANNEL_FILES = ('update.json.sig', 'update.json')          # 上传顺序：先签名，后清单
PATCH_ONLY_BODY = ('这个发行版只放自动更新用的补丁文件，完整安装包在 GitHub 的同名发行版。\n'
                   '启动器按清单里的校验值取这些补丁，不会把这里当下载页。')
CHANNEL_BODY = ('启动器自动更新的清单通道：附件是 update.json 和 update.json.sig，每次发版覆盖。\n'
                '这里不是版本，不要在这里找安装包。')
RETRY_ATTEMPTS = 4
RETRY_BASE_SECONDS = 2.0


class SyncError(RuntimeError):
    """任何一步不满足约定就停手，不做部分写入。"""


class Retryable(SyncError):
    """网络类失败：连接、超时、5xx、429。退避后可以重试。"""


def log(message: str) -> None:
    print(message, flush=True)


def retry_delay(attempt: int, retry_after: str | None = None) -> float:
    if retry_after and retry_after.isdigit():
        return min(float(retry_after), 60.0)
    return min(RETRY_BASE_SECONDS * (2 ** (attempt - 1)), 30.0)


def request(url: str, *, token: str | None = None, method: str = 'GET', data: bytes | None = None,
            headers: dict[str, str] | None = None, retry: bool = True, tolerate: tuple[int, ...] = ()) -> bytes:
    head = {'User-Agent': 'WTFML-gitee-sync'}
    if token:
        head['Authorization'] = f'token {token}'
    head.update(headers or {})
    req = urllib.request.Request(url, data=data, method=method, headers=head)
    for attempt in range(1, RETRY_ATTEMPTS + 1):
        try:
            with urllib.request.urlopen(req, timeout=120) as reply:
                return reply.read()
        except urllib.error.HTTPError as error:
            if error.code in tolerate:
                return b''
            message = f'{method} {url} 失败：HTTP {error.code} {error.read(400).decode("utf-8", "replace").strip()}'
            if error.code < 500 and error.code != 429:
                raise SyncError(message) from None
            if not retry or attempt == RETRY_ATTEMPTS:
                raise Retryable(message) from None
            delay = retry_delay(attempt, error.headers.get('Retry-After'))
            log(f'{message}，{delay:.0f} 秒后重试（{attempt}/{RETRY_ATTEMPTS}）')
            time.sleep(delay)
        except urllib.error.URLError as error:
            message = f'{method} {url} 失败：{error.reason}'
            if not retry or attempt == RETRY_ATTEMPTS:
                raise Retryable(message) from None
            delay = retry_delay(attempt)
            log(f'{message}，{delay:.0f} 秒后重试（{attempt}/{RETRY_ATTEMPTS}）')
            time.sleep(delay)
    raise SyncError(f'{method} {url} 失败')


def get_json(url: str, *, token: str | None = None) -> object:
    return json.loads(request(url, token=token, headers={'Accept': 'application/json'}))


def download(url: str, target: Path, *, token: str | None = None, limit: int = MAX_BYTES) -> None:
    target.parent.mkdir(parents=True, exist_ok=True)
    temporary = target.with_name(target.name + '.part')
    head = {'User-Agent': 'WTFML-gitee-sync'}
    if token:
        head['Authorization'] = f'token {token}'
    for attempt in range(1, RETRY_ATTEMPTS + 1):
        total = 0
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers=head), timeout=300) as reply, \
                    open(temporary, 'wb') as out:
                while True:
                    chunk = reply.read(1 << 20)
                    if not chunk:
                        break
                    total += len(chunk)
                    if total > limit:
                        raise SyncError(f'{url} 超过上限 {limit} 字节')
                    out.write(chunk)
            temporary.replace(target)
            return
        except urllib.error.HTTPError as error:
            message = f'下载 {url} 失败：HTTP {error.code}'
            if error.code < 500 and error.code != 429:
                raise SyncError(message) from None
            if attempt == RETRY_ATTEMPTS:
                raise Retryable(message) from None
            delay = retry_delay(attempt, error.headers.get('Retry-After'))
            log(f'{message}，{delay:.0f} 秒后重试（{attempt}/{RETRY_ATTEMPTS}）')
            time.sleep(delay)
        except urllib.error.URLError as error:
            message = f'下载 {url} 失败：{error.reason}'
            if attempt == RETRY_ATTEMPTS:
                raise Retryable(message) from None
            delay = retry_delay(attempt)
            log(f'{message}，{delay:.0f} 秒后重试（{attempt}/{RETRY_ATTEMPTS}）')
            time.sleep(delay)
    raise SyncError(f'下载 {url} 失败')


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with open(path, 'rb') as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b''):
            digest.update(chunk)
    return digest.hexdigest()


def check_name(name: str, what: str) -> None:
    if not NAME_RE.fullmatch(name):
        raise SyncError(f'{what} 的名字不合约定：{name!r}')


def check_tag(tag: str) -> None:
    if not TAG_RE.fullmatch(tag):
        raise SyncError(f'标签不合约定：{tag!r}')


def read_manifest(path: Path) -> tuple[dict, list[dict]]:
    """回 (清单, 要传的文件)。每个文件带 tag、name、size、sha256、patch。"""
    manifest = json.loads(path.read_text(encoding='utf-8'))
    if manifest.get('format') != FORMAT:
        raise SyncError(f'清单 format 不是 {FORMAT}')
    tag = manifest.get('tag', '')
    check_tag(tag)
    files: list[dict] = []
    for entry in manifest.get('packages', []):
        files.append({'tag': tag, 'name': entry['name'], 'size': entry['size'],
                      'sha256': entry['sha256'], 'patch': entry.get('kind') == 'patch'})
    for entry in manifest.get('chain', []):
        check_tag(entry['tag'])
        files.append({'tag': entry['tag'], 'name': entry['name'], 'size': entry['size'],
                      'sha256': entry['sha256'], 'patch': True})
    if not any(not item['patch'] for item in files):
        raise SyncError('清单里没有整包')
    for item in files:
        check_name(item['name'], '清单里的文件')
        if not 0 < item['size'] <= MAX_BYTES:
            raise SyncError(f"{item['name']} 的大小不合约定：{item['size']}")
    seen = set()
    for item in files:
        key = (item['tag'], item['name'])
        if key in seen:
            raise SyncError(f'清单里重复列了 {item["tag"]}/{item["name"]}')
        seen.add(key)
    return manifest, files


class Gitee:
    def __init__(self, owner: str, repo: str, token: str) -> None:
        self.owner, self.repo, self.token = owner, repo, token
        self.base = f'https://gitee.com/api/v5/repos/{owner}/{repo}'
        self.page = f'https://gitee.com/{owner}/{repo}/releases/download'

    def info(self) -> dict:
        data = get_json(self.base, token=self.token)
        if not isinstance(data, dict):
            raise SyncError('取 Gitee 仓库信息失败')
        return data

    def releases(self) -> list[dict]:
        data = get_json(f'{self.base}/releases?per_page=100', token=self.token)
        return data if isinstance(data, list) else []

    def create_release(self, tag: str, name: str, body: str, prerelease: bool, branch: str) -> dict:
        payload = json.dumps({'tag_name': tag, 'name': name, 'body': body,
                              'prerelease': prerelease, 'target_commitish': branch}).encode('utf-8')
        url = f'{self.base}/releases'
        for attempt in range(1, RETRY_ATTEMPTS + 1):
            try:
                data = json.loads(request(url, token=self.token, method='POST', data=payload,
                                          headers={'Content-Type': 'application/json'}, retry=False))
                if isinstance(data, dict) and 'id' in data:
                    return data
                raise SyncError(f'建发行版 {tag} 失败：{data}')
            except Retryable as error:
                # 回复丢了但发行版可能已经建好：按标签找一次，找到就算成。
                found = next((entry for entry in self.releases() if entry.get('tag_name') == tag), None)
                if found is not None:
                    return found
                if attempt == RETRY_ATTEMPTS:
                    raise SyncError(f'建发行版 {tag} 重试 {RETRY_ATTEMPTS} 次仍失败：{error}') from None
                delay = retry_delay(attempt)
                log(f'  建发行版 {tag} 第 {attempt} 次失败（{error}），{delay:.0f} 秒后重试')
                time.sleep(delay)
        raise SyncError(f'建发行版 {tag} 失败')

    def attachments(self, release_id: int) -> list[dict]:
        data = get_json(f'{self.base}/releases/{release_id}/attach_files?per_page=100', token=self.token)
        return data if isinstance(data, list) else []

    def delete_attachment(self, release_id: int, attach_id: int) -> None:
        # 404 当作已经删掉：重跑时旧附件可能早就不在了。
        request(f'{self.base}/releases/{release_id}/attach_files/{attach_id}', token=self.token, method='DELETE',
                tolerate=(404,))

    def upload(self, release_id: int, path: Path) -> dict:
        size = path.stat().st_size
        if size > GITEE_ATTACH_MAX:
            raise SyncError(f'{path.name} 超过 Gitee 单个附件上限 {GITEE_ATTACH_MAX} 字节')
        boundary = f'----wtfmlsync{uuid.uuid4().hex}'
        head = (f'--{boundary}\r\nContent-Disposition: form-data; name="file"; filename="{path.name}"\r\n'
                'Content-Type: application/octet-stream\r\n\r\n').encode('utf-8')
        tail = f'\r\n--{boundary}--\r\n'.encode('utf-8')
        body = head + path.read_bytes() + tail
        url = f'{self.base}/releases/{release_id}/attach_files'
        headers = {'Content-Type': f'multipart/form-data; boundary={boundary}'}
        last = ''
        for attempt in range(1, RETRY_ATTEMPTS + 1):
            try:
                data = json.loads(request(url, token=self.token, method='POST', data=body, headers=headers,
                                          retry=False))
                if isinstance(data, dict) and 'id' in data:
                    return data
                last = f'回复里没有附件 id：{data}'
            except Retryable as error:
                last = str(error)
            # 回复丢了但附件可能已经传上去：按名字和大小找一次，找到就算成，不会传第二遍。
            for entry in self.attachments(release_id):
                if entry.get('name') == path.name and entry.get('size') == size:
                    return entry
            if attempt == RETRY_ATTEMPTS:
                break
            delay = retry_delay(attempt)
            log(f'  上传 {path.name} 第 {attempt} 次失败（{last}），{delay:.0f} 秒后重试')
            time.sleep(delay)
        raise SyncError(f'上传 {path.name} 失败：{last}')

    def file_url(self, tag: str, name: str) -> str:
        return f'{self.page}/{tag}/{name}'


def fetch_github_release(repo: str, tag: str, token: str | None) -> dict:
    data = get_json(f'https://api.github.com/repos/{repo}/releases/tags/{tag}', token=token)
    if not isinstance(data, dict) or data.get('draft'):
        raise SyncError(f'GitHub 上没有 {tag} 的正式发行版')
    return data


def github_asset(release: dict, name: str) -> dict:
    for asset in release.get('assets', []):
        if asset.get('name') == name:
            return asset
    raise SyncError(f'GitHub 发行版 {release.get("tag_name")} 上没有 {name}')


def fetch_files(manifest: dict, files: list[dict], release: dict, work: Path, github_token: str | None) -> None:
    """把清单列出的文件下到 work 并逐个核对大小和 SHA-256；已核对过的不重下。"""
    wanted = [(manifest['tag'], 'update.json', manifest), (manifest['tag'], 'update.json.sig', None)]
    wanted += [(item['tag'], item['name'], item) for item in files]
    for tag, name, item in wanted:
        target = work / name
        if item is None:
            expected = None
        elif item is manifest:
            expected = None
        else:
            expected = (item['size'], item['sha256'])
        if target.exists() and (expected is None or
                                (target.stat().st_size == expected[0] and sha256_file(target) == expected[1])):
            continue
        source = github_asset(release, name)['browser_download_url']
        log(f'下载 {tag}/{name}')
        download(source, target, token=github_token)
        if expected and (target.stat().st_size != expected[0] or sha256_file(target) != expected[1]):
            raise SyncError(f'{name} 和清单对不上，不上传')


def attachment_matches(gitee: Gitee, tag: str, name: str, path: Path) -> bool:
    """Gitee 上 <tag>/<name> 这份附件和本地文件是不是同一份：下回来比 SHA-256。"""
    probe = path.with_name(f'.remote-{name}')
    try:
        download(gitee.file_url(tag, name), probe, token=gitee.token)
        return sha256_file(probe) == sha256_file(path)
    finally:
        if probe.exists():
            probe.unlink()


def sync_version_release(gitee: Gitee, tag: str, items: list[dict], work: Path, branch: str,
                         github: dict | None, dry_run: bool) -> None:
    """确保 <tag> 发行版存在，并把这一版的文件传上去。已有的发行版不改标题和说明。"""
    existing = next((entry for entry in gitee.releases() if entry.get('tag_name') == tag), None)
    has_zip = any(not item['patch'] for item in items)
    if existing is None:
        if has_zip and github is not None:
            name = github.get('name') or tag
            body = github.get('body') or tag
            prerelease = bool(github.get('prerelease'))
        else:
            name, body, prerelease = tag, PATCH_ONLY_BODY, True
        log(f'建发行版 {tag}（{"正式" if not prerelease else "预发布"}）')
        if dry_run:
            existing = {'id': 0}
        else:
            existing = gitee.create_release(tag, name, body, prerelease, branch)
    else:
        log(f'发行版 {tag} 已存在（id {existing["id"]}）')
    release_id = existing['id']
    # 试运行也要读现有附件，报告才和真跑一致；发行版还不存在时没有可读的。
    current = {} if (dry_run and not release_id) else {entry['name']: entry
                                                       for entry in gitee.attachments(release_id)}
    for item in items:
        path = work / item['name']
        old = current.get(item['name'])
        if old is not None:
            # 同名附件按内容判断：一样就跳过，不一样才删了重传。补丁只在这里被动更新，从不删除。
            if old.get('size') == item['size'] and attachment_matches(gitee, tag, item['name'], path):
                log(f'  跳过 {tag}/{item["name"]}（内容一致）')
                continue
            log(f'  替换 {tag}/{item["name"]}（内容不同）')
            if not dry_run:
                gitee.delete_attachment(release_id, old['id'])
        else:
            log(f'  上传 {tag}/{item["name"]}（{item["size"]} 字节）')
        if not dry_run:
            gitee.upload(release_id, path)


def sync_channel(gitee: Gitee, tag: str, work: Path, branch: str, dry_run: bool) -> None:
    """通道发行版：清单和签名都和本地一致就什么都不动；否则先删旧的两份，再传签名，最后传清单。
    删和传之间清单会 404 一小段，启动器会按顺序换到下一条线路。"""
    existing = next((entry for entry in gitee.releases() if entry.get('tag_name') == tag), None)
    if existing is None:
        log(f'建通道发行版 {tag}')
        if dry_run:
            existing = {'id': 0}
        else:
            existing = gitee.create_release(tag, tag, CHANNEL_BODY, True, branch)
    else:
        log(f'通道发行版 {tag} 已存在（id {existing["id"]}）')
    release_id = existing['id']
    current = {} if (dry_run and not release_id) else {entry['name']: entry
                                                       for entry in gitee.attachments(release_id)}
    if all(name in current and attachment_matches(gitee, tag, name, work / name) for name in CHANNEL_FILES):
        log('  清单和签名已是最新，跳过')
        return
    if not dry_run:
        for entry in current.values():
            if entry.get('name') in CHANNEL_FILES:
                gitee.delete_attachment(release_id, entry['id'])
    for name in CHANNEL_FILES:
        log(f'  上传 {tag}/{name}')
        if not dry_run:
            gitee.upload(release_id, work / name)


def prune_zips(gitee: Gitee, current_tag: str, dry_run: bool) -> None:
    """只删比当前版本更旧的发行版里的整包；清单只引用当前版的整包，旧整包用不到。
    按版本号比，不按「不等于当前标签」，否则补做旧版本时会把新版本的整包删掉。"""
    current = version_of(current_tag)
    for entry in gitee.releases():
        tag = entry.get('tag_name', '')
        if not TAG_RE.fullmatch(tag) or version_of(tag) >= current:
            continue
        for attach in gitee.attachments(entry['id']):
            name = attach.get('name', '')
            if name.endswith('.zip'):
                log(f'  删旧整包 {tag}/{name}')
                if not dry_run:
                    gitee.delete_attachment(entry['id'], attach['id'])


def self_check(gitee: Gitee, channel_tag: str, manifest: dict, files: list[dict], work: Path) -> None:
    """不带令牌按启动器的方式取一遍，核对大小和 SHA-256。"""
    wanted = [(channel_tag, 'update.json', None), (channel_tag, 'update.json.sig', None)]
    wanted += [(item['tag'], item['name'], item) for item in files]
    for tag, name, item in wanted:
        url = gitee.file_url(tag, name)
        probe = work / f'.check-{name}'
        download(url, probe)
        size = probe.stat().st_size
        digest = sha256_file(probe)
        probe.unlink()
        if item is None:
            local = work / name
            if size != local.stat().st_size or digest != sha256_file(local):
                raise SyncError(f'自检不过：{url} 和本地 {name} 不是同一份')
        elif size != item['size'] or digest != item['sha256']:
            raise SyncError(f'自检不过：{url} 和清单对不上')
        log(f'  自检 {tag}/{name} {size} 字节 {digest[:12]}')


def version_of(tag: str) -> tuple[int, ...]:
    return tuple(int(part) for part in tag[1:].split('.'))


def resolve_latest_tag(github_repo: str, token: str | None) -> str:
    """GitHub 上最新的正式版（不含草稿和预发布）的标签。"""
    data = get_json(f'https://api.github.com/repos/{github_repo}/releases/latest', token=token)
    tag = data.get('tag_name', '') if isinstance(data, dict) else ''
    check_tag(tag)
    return tag


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--tag', default='', help='要同步的发行版标签，如 v0.8.5')
    parser.add_argument('--latest', action='store_true', help='同步 GitHub 上最新的正式版，和 --tag 二选一')
    parser.add_argument('--github-repo', default='Hyperlands/WTFML')
    parser.add_argument('--gitee-repo', default='', help='owner/repo；默认 GITEE_OWNER/GITEE_REPO')
    parser.add_argument('--channel-tag', default='update-channel')
    parser.add_argument('--work-dir', default='', help='下载目录；默认 build/gitee-sync/<标签>')
    parser.add_argument('--prune-zips', action='store_true', help='删掉更早版本发行版里的 zip')
    parser.add_argument('--dry-run', action='store_true', help='只说要做什么，不写 Gitee')
    args = parser.parse_args()

    token = os.environ.get('GITEE_TOKEN', '').strip()
    if not token:
        raise SyncError('缺少环境变量 GITEE_TOKEN')
    if args.gitee_repo:
        owner, _, repo = args.gitee_repo.partition('/')
    else:
        owner, repo = os.environ.get('GITEE_OWNER', ''), os.environ.get('GITEE_REPO', '')
    if not owner or not repo:
        raise SyncError('缺少 Gitee 仓库：给 --gitee-repo 或 GITEE_OWNER/GITEE_REPO')
    github_token = os.environ.get('GITHUB_TOKEN', '').strip() or None
    if args.latest:
        if args.tag:
            raise SyncError('--tag 和 --latest 只能给一个')
        args.tag = resolve_latest_tag(args.github_repo, github_token)
        log(f'GitHub 最新正式版：{args.tag}')
    if not args.tag:
        raise SyncError('要给 --tag 或 --latest')
    check_tag(args.tag)
    work = Path(args.work_dir or Path('build') / 'gitee-sync' / args.tag)
    work.mkdir(parents=True, exist_ok=True)

    gitee = Gitee(owner, repo, token)
    info = gitee.info()
    if info.get('private'):
        raise SyncError(f'{owner}/{repo} 是私有仓库，启动器匿名取不到附件')
    branch = info.get('default_branch')
    if not branch:
        raise SyncError(f'{owner}/{repo} 没有默认分支，先在仓库里初始化一个提交')

    release = fetch_github_release(args.github_repo, args.tag, github_token)
    manifest_path = work / 'update.json'
    if not manifest_path.exists():
        download(github_asset(release, 'update.json')['browser_download_url'], manifest_path,
                 token=github_token)
    manifest, files = read_manifest(manifest_path)
    if manifest['tag'] != args.tag:
        raise SyncError(f'清单里的标签 {manifest["tag"]} 和 --tag {args.tag} 不一致')
    fetch_files(manifest, files, release, work, github_token)
    log(f'清单 {manifest["version"]}：{len(files)} 个文件已核对')

    by_tag: dict[str, list[dict]] = {}
    for item in files:
        by_tag.setdefault(item['tag'], []).append(item)
    for tag in sorted(by_tag):
        sync_version_release(gitee, tag, by_tag[tag], work, branch,
                             release if tag == args.tag else None, args.dry_run)
    sync_channel(gitee, args.channel_tag, work, branch, args.dry_run)
    if args.prune_zips:
        prune_zips(gitee, args.tag, args.dry_run)
    if args.dry_run:
        log('试运行结束，没有写 Gitee')
        return 0
    log('收尾自检（不带令牌）')
    self_check(gitee, args.channel_tag, manifest, files, work)
    log('同步完成')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except SyncError as error:
        print(f'同步失败：{error}', file=sys.stderr, flush=True)
        sys.exit(1)
