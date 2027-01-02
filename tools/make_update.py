#!/usr/bin/env python3
"""构建 WTFML 启动器自动更新需要的文件：update.json、update.json.sig 和 *.wtfmpatch。

格式约定见 docs/features/LAUNCHER_UPDATE.md 的「发布文件」一节，启动器的 `src/update/` 按同一份读。

  make_update.py build --tag v0.8.0 --exe WTFMinecraftLauncher-v0.8.0.exe \
                       --zip WTFMinecraftLauncher-v0.8.0.zip --out DIR \
                       [--old v0.7.0=...exe [--old-manifest update.json --published LIST.txt]] \
                       [--key-file KEY.pem]
  make_update.py selftest

私钥从环境变量 UPDATE_SIGNING_KEY（PKCS#8 PEM 内容）或 --key-file 读，任何输出里都不打印。
bsdiff 用 bsdiff4 包，签名用 cryptography，LZMS 用 ctypes 调 cabinet.dll，三者版本由工作流写死。
"""
from __future__ import annotations

import argparse
import base64
import ctypes
import hashlib
import json
import os
import re
import struct
import sys
import time
from pathlib import Path

FORMAT = 1                      # 清单格式版本，写死；启动器只认 1
MAGIC = b'WTFMPD01'             # 补丁解压后头 8 字节
HEADER = struct.Struct('<8sQQQQ')   # 魔数、新 exe 大小、控制块条数、diff 字节数、extra 字节数
CONTROL = struct.Struct('<qqq')     # 每条控制块：diff 长度、extra 长度、旧文件指针位移
MAX_BYTES = 512 * 1024 * 1024   # 清单里任何文件的上限，超过就是无效清单
MAX_PATCH_BLOB = 2 * 1024 * 1024 * 1024  # 补丁解压后的上限
TAG_RE = re.compile(r'v\d+(?:\.\d+)*')
NAME_RE = re.compile(r'[A-Za-z0-9][A-Za-z0-9._-]{0,199}')   # 标签和文件名，同启动器的 isPlainName
CHAIN_KEYS = ('tag', 'name', 'size', 'sha256', 'from', 'to', 'toSize')
# 启动器程序里内置的公钥（X||Y，64 字节十六进制），签完必须用它验得过。
PUBLIC_KEY = ('65bea598ebc8bc62ca354cd71e20f736951fbd3e0780bca0c2e137334a55c4e8'
              'cffd739f645375130c816020c20b8c3afd02be5e49ea94e9f5a8fc233a2dda89')

COMPRESS_ALGORITHM_LZMS = 5
ERROR_INSUFFICIENT_BUFFER = 122


class UpdateError(Exception):
    """给发布者看的错误，打印后以非零退出。"""


# ---------------------------------------------------------------- LZMS（cabinet.dll）

_cabinet = None


def _cabinet_dll():
    global _cabinet
    if _cabinet is None:
        if os.name != 'nt':
            raise UpdateError('LZMS 要用 Windows 的 cabinet.dll')
        dll = ctypes.WinDLL('cabinet.dll', use_last_error=True)
        for name in ('CreateCompressor', 'CreateDecompressor'):
            fn = getattr(dll, name)
            fn.argtypes = [ctypes.c_uint32, ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
            fn.restype = ctypes.c_int
        buffer_sig = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
                      ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
        for name in ('Compress', 'Decompress'):
            fn = getattr(dll, name)
            fn.argtypes = buffer_sig
            fn.restype = ctypes.c_int
        for name in ('CloseCompressor', 'CloseDecompressor'):
            fn = getattr(dll, name)
            fn.argtypes = [ctypes.c_void_p]
            fn.restype = ctypes.c_int
        _cabinet = dll
    return _cabinet


def lzms_compress(data: bytes) -> bytes:
    """缓冲区模式、不加 COMPRESS_RAW 的 LZMS 压缩。"""
    dll = _cabinet_dll()
    handle = ctypes.c_void_p()
    if not dll.CreateCompressor(COMPRESS_ALGORITHM_LZMS, None, ctypes.byref(handle)):
        raise UpdateError(f'CreateCompressor 失败（错误码 {ctypes.get_last_error()}）')
    try:
        src = ctypes.create_string_buffer(data)
        cap = max(len(data) + (1 << 16), 1 << 16)
        while cap <= len(data) * 2 + (1 << 24):
            out = ctypes.create_string_buffer(cap)
            written = ctypes.c_size_t(0)
            if dll.Compress(handle, src, len(data), out, cap, ctypes.byref(written)):
                return out.raw[:written.value]
            if ctypes.get_last_error() != ERROR_INSUFFICIENT_BUFFER:
                raise UpdateError(f'LZMS 压缩失败（错误码 {ctypes.get_last_error()}）')
            cap *= 2
        raise UpdateError('LZMS 压缩输出超出预期大小')
    finally:
        dll.CloseCompressor(handle)


def _grow_sizes(compressed: int):
    want = max(compressed * 8, 1 << 16)
    while want <= MAX_PATCH_BLOB:
        yield want
        want *= 2


def lzms_decompress(data: bytes, size: int | None = None) -> bytes:
    """size 给定时按它分配输出缓冲；为 None 时从小到大试，直到解压成功。"""
    if not data:
        raise UpdateError('压缩数据为空')
    dll = _cabinet_dll()
    handle = ctypes.c_void_p()
    if not dll.CreateDecompressor(COMPRESS_ALGORITHM_LZMS, None, ctypes.byref(handle)):
        raise UpdateError(f'CreateDecompressor 失败（错误码 {ctypes.get_last_error()}）')
    try:
        src = ctypes.create_string_buffer(data)
        attempts = [size] if size is not None else _grow_sizes(len(data))
        for want in attempts:
            out = ctypes.create_string_buffer(max(want, 1))
            written = ctypes.c_size_t(0)
            if dll.Decompress(handle, src, len(data), out, want, ctypes.byref(written)):
                return out.raw[:written.value]
            if ctypes.get_last_error() != ERROR_INSUFFICIENT_BUFFER:
                raise UpdateError(f'LZMS 解压失败（错误码 {ctypes.get_last_error()}）')
        raise UpdateError('LZMS 解压输出超出上限')
    finally:
        dll.CloseDecompressor(handle)


# ---------------------------------------------------------------- 补丁

def _decode_offt(raw: bytes, pos: int) -> int:
    """bsdiff 的 off_t 写法：前 7 字节小端存绝对值，最高字节的最高位是符号。"""
    magnitude = int.from_bytes(bytes(raw[pos:pos + 7]) + bytes([raw[pos + 7] & 0x7F]), 'little')
    return -magnitude if raw[pos + 7] & 0x80 else magnitude


def build_patch(old: bytes, new: bytes) -> bytes:
    """bsdiff 原始数据按头 + 控制块 + diff + extra 排好，再整体 LZMS 压缩。"""
    import bsdiff4.core

    raw_controls, diff, extra = bsdiff4.core.diff(old, new)
    # bsdiff4 1.3 起把控制块返回成打包好的三元组字节（符号位在最高字节，和 bsdiff 原版一致）；
    # 1.2 返回 (diff 长度, extra 长度, 位移) 的元组列表。写入补丁时统一成小端补码 i64。
    if isinstance(raw_controls, (bytes, bytearray, memoryview)):
        if len(raw_controls) % CONTROL.size:
            raise UpdateError('bsdiff 控制块长度不对')
        raw = bytes(raw_controls)
        controls = [(_decode_offt(raw, pos), _decode_offt(raw, pos + 8), _decode_offt(raw, pos + 16))
                    for pos in range(0, len(raw), CONTROL.size)]
    else:
        controls = raw_controls
    blob = [HEADER.pack(MAGIC, len(new), len(controls), len(diff), len(extra))]
    for d_len, e_len, seek in controls:
        blob.append(CONTROL.pack(int(d_len), int(e_len), int(seek)))
    blob.append(diff)
    blob.append(extra)
    return lzms_compress(b''.join(blob))


def apply_patch(patch: bytes, old: bytes) -> bytes:
    """按任务书的还原办法还原；所有长度都查越界。"""
    raw = lzms_decompress(patch)
    if len(raw) < HEADER.size:
        raise UpdateError('补丁解压后不够一个头')
    magic, new_size, count, diff_len, extra_len = HEADER.unpack_from(raw, 0)
    if magic != MAGIC:
        raise UpdateError('补丁头的魔数不对')
    if new_size > MAX_BYTES:
        raise UpdateError('补丁声明的新文件大小超出上限')
    controls_end = HEADER.size + count * CONTROL.size
    if controls_end > len(raw):
        raise UpdateError('控制块超出补丁数据')
    if controls_end + diff_len + extra_len != len(raw):
        raise UpdateError('diff 块和 extra 块长度与头对不上')
    diff = raw[controls_end:controls_end + diff_len]
    extra = raw[controls_end + diff_len:]

    out = bytearray()
    oldpos = 0
    dpos = 0
    epos = 0
    for i in range(count):
        d_len, e_len, seek = CONTROL.unpack_from(raw, HEADER.size + i * CONTROL.size)
        if d_len < 0 or e_len < 0:
            raise UpdateError('控制块里有负长度')
        if dpos + d_len > diff_len or epos + e_len > extra_len:
            raise UpdateError('控制块指向 diff 或 extra 之外')
        if len(out) + d_len + e_len > new_size:
            raise UpdateError('还原长度超出新文件大小')
        if d_len:
            if oldpos < 0:
                pad = min(d_len, -oldpos)
                segment = bytes(pad) + old[0:max(d_len - pad, 0)]
            else:
                segment = old[oldpos:oldpos + d_len]
            if len(segment) < d_len:
                segment += bytes(d_len - len(segment))
            out += bytes((a + b) & 0xFF for a, b in zip(segment, diff[dpos:dpos + d_len]))
        dpos += d_len
        oldpos += d_len
        if e_len:
            out += extra[epos:epos + e_len]
        epos += e_len
        oldpos += seek
    if len(out) != new_size:
        raise UpdateError('还原出来的长度和新文件大小不一致')
    return bytes(out)


# ---------------------------------------------------------------- 签名

def _public_key_object(public_hex: str):
    from cryptography.hazmat.primitives.asymmetric import ec

    key_hex = public_hex.strip().lower()
    if len(key_hex) != 128 or any(c not in '0123456789abcdef' for c in key_hex):
        raise UpdateError('公钥不是 64 字节十六进制')
    return ec.EllipticCurvePublicNumbers(
        int(key_hex[:64], 16), int(key_hex[64:], 16), ec.SECP256R1()).public_key()


def sign_bytes(data: bytes, key_pem: bytes, public_hex: str | None = None) -> str:
    """对原始字节做 ECDSA P-256 + SHA-256，返回 64 字节 r||s 的 base64。"""
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec, utils

    if public_hex is None:
        public_hex = PUBLIC_KEY

    try:
        key = serialization.load_pem_private_key(key_pem, password=None)
    except Exception as exc:
        raise UpdateError('私钥解析失败（要求 PKCS#8 PEM）') from exc
    if not isinstance(key, ec.EllipticCurvePrivateKey) or not isinstance(key.curve, ec.SECP256R1):
        raise UpdateError('私钥不是 P-256（secp256r1）密钥')
    numbers = key.public_key().public_numbers()
    derived = (numbers.x.to_bytes(32, 'big') + numbers.y.to_bytes(32, 'big')).hex()
    if public_hex and derived != public_hex.strip().lower():
        raise UpdateError('私钥和程序内置公钥不是一对，检查仓库 Secret UPDATE_SIGNING_KEY')
    r, s = utils.decode_dss_signature(key.sign(data, ec.ECDSA(hashes.SHA256())))
    raw = r.to_bytes(32, 'big') + s.to_bytes(32, 'big')
    return base64.b64encode(raw).decode('ascii')


def verify_bytes(data: bytes, sig_b64: str, public_hex: str | None = None) -> None:
    """用公钥验签名，不对就抛 UpdateError。"""
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec, utils

    if public_hex is None:
        public_hex = PUBLIC_KEY

    try:
        raw = base64.b64decode(sig_b64.strip().encode('ascii'), validate=True)
    except Exception as exc:
        raise UpdateError('签名不是合法的 base64') from exc
    if len(raw) != 64:
        raise UpdateError('签名不是 64 字节')
    signature = utils.encode_dss_signature(int.from_bytes(raw[:32], 'big'),
                                           int.from_bytes(raw[32:], 'big'))
    try:
        _public_key_object(public_hex).verify(signature, data, ec.ECDSA(hashes.SHA256()))
    except UpdateError:
        raise
    except Exception as exc:
        raise UpdateError('签名和公钥对不上') from exc


def load_key(key_file: str | None) -> bytes:
    """私钥内容不打印，只在出错时说明原因。"""
    if key_file:
        path = Path(key_file)
        if not path.is_file():
            raise UpdateError(f'找不到私钥文件：{path}')
        pem = path.read_bytes()
    else:
        pem = os.environ.get('UPDATE_SIGNING_KEY', '').encode('utf-8')
        if not pem.strip():
            raise UpdateError('没给私钥：设置 UPDATE_SIGNING_KEY 环境变量或传 --key-file')
    if b'\\n' in pem:  # 环境变量里可能存成一行带转义的写法
        pem = pem.replace(b'\\n', b'\n')
    if b'-----BEGIN' not in pem:
        raise UpdateError('私钥不是 PEM 内容')
    return pem


# ---------------------------------------------------------------- 清单

def sha256_file(path: Path) -> tuple[str, int]:
    digest = hashlib.sha256()
    size = 0
    with path.open('rb') as handle:
        while chunk := handle.read(1 << 20):
            digest.update(chunk)
            size += len(chunk)
    return digest.hexdigest(), size


def check_zip_exe(zip_path: Path, exe_name: str, exe_sha: str) -> None:
    """zip 里根目录要有同一个 exe，内容和单独上传的那份一致。"""
    import zipfile

    try:
        with zipfile.ZipFile(zip_path) as archive:
            names = [info.filename for info in archive.infolist() if not info.is_dir()]
            if exe_name not in names:
                raise UpdateError(f'zip 里没有 {exe_name}，现在是 {names or "空"}')
            digest = hashlib.sha256()
            with archive.open(exe_name) as handle:
                while chunk := handle.read(1 << 20):
                    digest.update(chunk)
    except zipfile.BadZipFile as exc:
        raise UpdateError(f'{zip_path.name} 不是有效的 zip') from exc
    if digest.hexdigest() != exe_sha:
        raise UpdateError(f'zip 里的 {exe_name} 和单独上传的 exe 内容不一致')


def check_size_sha(entry: dict, what: str) -> None:
    size = entry.get('size')
    if not isinstance(size, int) or isinstance(size, bool) or size <= 0 or size > MAX_BYTES:
        raise UpdateError(f'清单里 {what} 的 size 不在 1..512 MiB 内')
    sha = entry.get('sha256')
    if not isinstance(sha, str) or len(sha) != 64 or any(c not in '0123456789abcdef' for c in sha):
        raise UpdateError(f'清单里 {what} 的 sha256 不是 64 位小写十六进制')


def check_name(name, what: str) -> None:
    if not isinstance(name, str) or not NAME_RE.fullmatch(name):
        raise UpdateError(f'清单里的{what}不是普通文件名')


def check_manifest(manifest: dict) -> None:
    """照启动器的判据检查清单，不合规就是无效清单。"""
    if not isinstance(manifest, dict):
        raise UpdateError('清单不是 JSON 对象')
    if manifest.get('format') != FORMAT:
        raise UpdateError('清单 format 不是 1')
    if not isinstance(manifest.get('version'), str) or not manifest['version']:
        raise UpdateError('清单缺 version')
    check_name(manifest.get('tag'), '标签')
    exe = manifest.get('exe')
    if not isinstance(exe, dict):
        raise UpdateError('清单缺 exe')
    check_size_sha(exe, 'exe')
    packages = manifest.get('packages')
    if not isinstance(packages, list) or not packages:
        raise UpdateError('清单缺 packages')
    zips = 0
    for item in packages:
        if not isinstance(item, dict):
            raise UpdateError('清单 packages 里有不是对象的项')
        kind = item.get('kind')
        name = item.get('name')
        check_name(name, '文件名')
        if kind == 'patch':
            check_size_sha({k: v for k, v in item.items() if k != 'from'}, f'补丁 {name}')
            check_size_sha({'sha256': item.get('from'), 'size': 1}, f'补丁 {name} 的 from')
        elif kind == 'zip':
            zips += 1
            check_size_sha(item, f'zip {name}')
        else:
            raise UpdateError(f'清单里有未知的 kind：{kind}')
    if zips != 1:
        raise UpdateError(f'清单里要恰好一个 zip，现在是 {zips} 个')
    chain = manifest.get('chain', [])
    if not isinstance(chain, list):
        raise UpdateError('清单 chain 不是数组')
    for item in chain:
        if not isinstance(item, dict):
            raise UpdateError('清单 chain 里有不是对象的项')
        check_name(item.get('tag'), '标签')
        check_name(item.get('name'), '文件名')
        name = item['name']
        check_size_sha(item, f'补丁 {name}')
        check_size_sha({'sha256': item.get('from'), 'size': 1}, f'补丁 {name} 的 from')
        check_size_sha({'sha256': item.get('to'), 'size': item.get('toSize')}, f'补丁 {name} 的 to / toSize')


def read_history(path: Path, old_tag: str, old_sha: str, published: set[str]) -> list[dict]:
    """上一版清单里列过、发布页上还在的补丁，写成 chain 的格式。清单读不了或对不上就打印原因、回空列表。

    published 是各版发布页现有的附件，每个写成 标签/文件名。
    """
    try:
        raw = path.read_bytes()
        verify_bytes(raw, path.with_name(path.name + '.sig').read_text('ascii'))
        manifest = json.loads(raw)
        check_manifest(manifest)
        if manifest['tag'] != old_tag or manifest['exe']['sha256'] != old_sha:
            raise UpdateError(f'清单写的是 {manifest["tag"]}，或它的 exe 和现在的 {old_tag} exe 不是同一份')
    except (OSError, ValueError, UpdateError) as exc:
        print(f'没有接上以前的补丁，chain 留空：{exc}')
        return []
    exe = manifest['exe']
    own = [dict(item, tag=old_tag, to=exe['sha256'], toSize=exe['size'])
           for item in manifest['packages'] if item['kind'] == 'patch']
    history = []
    for item in own + manifest.get('chain', []):
        where = f'{item["tag"]}/{item["name"]}'
        if where in published:
            history.append({key: item[key] for key in CHAIN_KEYS})
        else:
            print(f'跳过 {where}：发布页上已经没有这份补丁')
    return history


def build_chain(history: list[dict], old_sha: str, patch_size: int, zip_size: int) -> list[dict]:
    """从上一版往回接：每个旧 exe 只留合计最小的一条路，合计（含本版补丁）不小于 zip 的不要。"""
    totals = {old_sha: patch_size}
    chain = []
    while True:
        ready = [(totals[item['to']] + item['size'], index) for index, item in enumerate(history)
                 if item['to'] in totals and item['from'] not in totals]
        if not ready or min(ready)[0] >= zip_size:
            return chain
        total, index = min(ready)
        totals[history[index]['from']] = total
        chain.append(history[index])


# ---------------------------------------------------------------- build

def cmd_build(args) -> int:
    tag = args.tag.strip()
    if not TAG_RE.fullmatch(tag):
        raise UpdateError(f'标签格式不对：{tag}，要像 v0.8.2')
    version = tag[1:]
    exe_path = Path(args.exe)
    zip_path = Path(args.zip)
    out_dir = Path(args.out)
    exe_name = f'WTFMinecraftLauncher-{tag}.exe'
    zip_name = f'WTFMinecraftLauncher-{tag}.zip'
    if exe_path.name != exe_name:
        raise UpdateError(f'新 exe 要叫 {exe_name}，现在是 {exe_path.name}')
    if zip_path.name != zip_name:
        raise UpdateError(f'zip 要叫 {zip_name}，现在是 {zip_path.name}')
    for path in (exe_path, zip_path):
        if not path.is_file():
            raise UpdateError(f'找不到文件：{path}')

    # 先查私钥和内置公钥是不是一对，再花时间做补丁
    public_hex = args.public_key.strip() if args.public_key else PUBLIC_KEY
    if args.public_key:
        print('注意：用了外部传入的公钥，只供本机测试')
    key_pem = load_key(args.key_file)
    sign_bytes(b'', key_pem, public_hex)

    if args.old:
        if '=' not in args.old:
            raise UpdateError(f'--old 要写成 标签=exe路径：{args.old}')
        old_tag, old_path = (part.strip() for part in args.old.split('=', 1))
        if not TAG_RE.fullmatch(old_tag):
            raise UpdateError(f'旧版本标签格式不对：{old_tag}')
        if old_tag == tag:
            raise UpdateError(f'旧版本不能是当前版本 {tag}')
        if not Path(old_path).is_file():
            raise UpdateError(f'找不到旧版本 exe：{old_path}')
    published = set()
    if args.old_manifest:
        if not args.published or not Path(args.published).is_file():
            raise UpdateError('给了 --old-manifest 就要用 --published 给出各版发布页现有的附件')
        published = set(Path(args.published).read_text('utf-8-sig').splitlines())

    exe_sha, exe_size = sha256_file(exe_path)
    zip_sha, zip_size = sha256_file(zip_path)
    for name, size in ((exe_name, exe_size), (zip_name, zip_size)):
        if size > MAX_BYTES:
            raise UpdateError(f'{name} 超过 512 MiB，启动器会当清单无效')
    check_zip_exe(zip_path, exe_name, exe_sha)

    new_data = exe_path.read_bytes()
    out_dir.mkdir(parents=True, exist_ok=True)
    for stale in [out_dir / 'update.json', out_dir / 'update.json.sig', *out_dir.glob('*.wtfmpatch')]:
        if stale.exists():
            stale.unlink()

    patches = []
    chain = []
    old_data = Path(old_path).read_bytes() if args.old else new_data
    old_sha = hashlib.sha256(old_data).hexdigest()
    if old_sha == exe_sha:
        print('不做补丁：' + (f'{old_tag} 的 exe 和 {tag} 是同一份' if args.old else '没给旧版本'))
    else:
        name = f'WTFMinecraftLauncher-{old_tag}-to-{tag}.wtfmpatch'
        started = time.perf_counter()
        patch = build_patch(old_data, new_data)
        made = time.perf_counter()
        if len(patch) >= zip_size:
            print(f'不做补丁：{name} 有 {len(patch)} 字节，不比 zip 的 {zip_size} 字节小')
        else:
            (out_dir / name).write_bytes(patch)
            # 写完立刻按还原办法读回来还原一遍
            restored = apply_patch((out_dir / name).read_bytes(), old_data)
            verified = time.perf_counter()
            if hashlib.sha256(restored).hexdigest() != exe_sha:
                raise UpdateError(f'{name} 还原后和 {exe_name} 的 SHA-256 不一致，已停手')
            patches.append({'kind': 'patch', 'from': old_sha, 'name': name,
                            'size': len(patch), 'sha256': hashlib.sha256(patch).hexdigest()})
            print(f'{name}  {len(patch)} 字节  生成 {made - started:.1f}s  还原校验 {verified - made:.1f}s  OK')
            if args.old_manifest:
                chain = build_chain(read_history(Path(args.old_manifest), old_tag, old_sha, published),
                                    old_sha, len(patch), zip_size)
            else:
                print(f'没给 {old_tag} 的 update.json，chain 留空')
            for item in chain:
                print(f'接上 {item["tag"]}/{item["name"]}  {item["size"]} 字节')

    packages = patches + [{'kind': 'zip', 'name': zip_name, 'size': zip_size, 'sha256': zip_sha}]
    manifest = {
        'format': FORMAT,
        'version': version,
        'tag': tag,
        'exe': {'size': exe_size, 'sha256': exe_sha},
        'packages': packages,
        'chain': chain,
    }
    check_manifest(manifest)
    raw = (json.dumps(manifest, ensure_ascii=False, indent=2) + '\n').encode('utf-8')
    (out_dir / 'update.json').write_bytes(raw)
    signature = sign_bytes(raw, key_pem, public_hex)
    (out_dir / 'update.json.sig').write_bytes((signature + '\n').encode('ascii'))
    # 用（内置或测试）公钥验一遍写出来的文件，防止 Secret 和程序里的公钥不是一对
    verify_bytes((out_dir / 'update.json').read_bytes(),
                 (out_dir / 'update.json.sig').read_text('ascii'), public_hex)
    print(f'update.json（{len(raw)} 字节）与 update.json.sig 已写出并验签通过')
    print(f'产物目录：{out_dir.resolve()}')
    return 0


# ---------------------------------------------------------------- selftest

def cmd_selftest() -> None:
    import tempfile

    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    # LZMS 往返
    blobs = [b'', b'a', bytes(range(256)) * 8, os.urandom(5000), b'x' * 200000]
    for index, blob in enumerate(blobs):
        if not blob:
            continue
        packed = lzms_compress(blob)
        assert lzms_decompress(packed, len(blob)) == blob, f'LZMS 往返失败 #{index}'
        assert lzms_decompress(packed) == blob, f'LZMS 自动放大解压失败 #{index}'

    # 补丁往返
    cases = [
        (b'', b'hello world'),
        (b'hello world', b''),
        (b'hello world', b'hello brave world'),
        (os.urandom(3000), os.urandom(3000)),
        (bytes(range(256)) * 20, bytes(range(128)) * 25),
    ]
    for index, (old, new) in enumerate(cases):
        patch = build_patch(old, new)
        assert apply_patch(patch, old) == new, f'补丁还原失败 #{index}'
    # 与 bsdiff4 自带的还原核对一次
    import bsdiff4
    old = b'The quick brown fox ' * 50
    new = b'The quick red fox ' * 50 + b'tail'
    assert apply_patch(build_patch(old, new), old) == bsdiff4.patch(old, bsdiff4.diff(old, new))

    # 坏补丁：这三种必须直接抛 UpdateError
    good = build_patch(b'old data ' * 100, b'new data ' * 110)
    bad_cases = {
        '空补丁': b'',
        '不是压缩数据': b'WTFMPD01-not-compressed' * 4,
        '截断': good[:max(len(good) // 2, 1)],
    }
    for name, blob in bad_cases.items():
        try:
            apply_patch(blob, b'old data ' * 100)
        except UpdateError:
            pass
        else:
            raise AssertionError(f'坏补丁没被拦住：{name}')
    # 翻转字节：压缩流里翻一个字节不一定会坏，偶尔还能还原出正确结果（解压后内容错由 exe 的 SHA-256 兜底），
    # 所以每一处只要求抛 UpdateError 或返回字节串，别的异常和静默出错都不收；至少要有一处被判坏。
    rejected = 0
    for pos in range(len(good)):
        blob = good[:pos] + bytes([good[pos] ^ 0xFF]) + good[pos + 1:]
        try:
            restored = apply_patch(blob, b'old data ' * 100)
        except UpdateError:
            rejected += 1
        else:
            assert isinstance(restored, bytes), f'翻转第 {pos} 字节后返回了非字节串'
    assert rejected > 0, '翻转字节一个都没被拦住'

    def make_raw(magic: bytes, new_size: int, count: int, controls: list[tuple[int, int, int]],
                 diff: bytes, extra: bytes) -> bytes:
        body = HEADER.pack(magic, new_size, count, len(diff), len(extra))
        body += b''.join(CONTROL.pack(*c) for c in controls)
        return lzms_compress(body + diff + extra)

    old = b'abcdefgh'
    raw_bad = {
        '魔数不对': make_raw(b'BADMAGIC', 3, 1, [(1, 1, 0)], b'\x01', b'xy'),
        '补丁头太短': lzms_compress(b'WTFMPD01'),
        '控制块越界': make_raw(MAGIC, 6, 2, [(1, 1, 0), (1, 1, 0)], b'\x01\x02', b'xy'),
        '控制块指向 diff 之外': make_raw(MAGIC, 6, 1, [(5, 1, 0)], b'\x01\x02', b'xy'),
        '控制块指向 extra 之外': make_raw(MAGIC, 6, 1, [(1, 5, 0)], b'\x01\x02', b'xy'),
        '控制块负长度': make_raw(MAGIC, 6, 1, [(-1, 1, 0)], b'\x01\x02', b'xy'),
        '还原长度超出新文件大小': make_raw(MAGIC, 1, 1, [(1, 2, 0)], b'\x01', b'xyz'),
        '头和块长度对不上': lzms_compress(HEADER.pack(MAGIC, 6, 1, 5, 2) + CONTROL.pack(1, 1, 0) + b'\x01xy'),
    }
    for name, blob in raw_bad.items():
        try:
            apply_patch(blob, old)
        except UpdateError:
            pass
        else:
            raise AssertionError(f'坏补丁没被拦住：{name}')
    # 旧文件越界的地方当 0
    patch = make_raw(MAGIC, 3, 1, [(3, 0, 0)], b'\x01\x01\x01', b'')
    assert apply_patch(patch, b'') == b'\x01\x01\x01', '旧文件越界没当 0'
    patch = make_raw(MAGIC, 3, 2, [(0, 0, -2), (3, 0, 0)], b'\x01\x01\x01', b'')
    assert apply_patch(patch, b'\x7f' * 4) == b'\x01\x01\x80', '旧文件负指针处理不对'
    patch = make_raw(MAGIC, 3, 2, [(0, 0, 99), (3, 0, 0)], b'\x01\x01\x01', b'')
    assert apply_patch(patch, b'\x7f' * 4) == b'\x01\x01\x01', '旧文件指针越过末尾没当 0'

    # 签名：临时密钥签、验、改一个字节失败
    private_key = ec.generate_private_key(ec.SECP256R1())
    pem = private_key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                    serialization.NoEncryption())
    numbers = private_key.public_key().public_numbers()
    temp_public = (numbers.x.to_bytes(32, 'big') + numbers.y.to_bytes(32, 'big')).hex()
    data = b'{"format":1}'
    sig = sign_bytes(data, pem, temp_public)
    verify_bytes(data, sig + '\n', temp_public)
    try:
        verify_bytes(data + b' ', sig, temp_public)
    except UpdateError:
        pass
    else:
        raise AssertionError('改了数据还验得过签名')
    for bad_sig in ('', 'not base64!!', base64.b64encode(b'short').decode('ascii')):
        try:
            verify_bytes(data, bad_sig, temp_public)
        except UpdateError:
            pass
        else:
            raise AssertionError(f'坏签名没被拦住：{bad_sig!r}')
    # 私钥和内置公钥不是一对时得报错
    try:
        sign_bytes(data, pem, PUBLIC_KEY)
    except UpdateError:
        pass
    else:
        raise AssertionError('临时私钥居然过得了内置公钥检查')

    # 私钥来源
    with tempfile.TemporaryDirectory() as tmp:
        key_path = Path(tmp) / 'key.pem'
        key_path.write_bytes(pem)
        assert load_key(str(key_path)) == pem
        saved = os.environ.get('UPDATE_SIGNING_KEY')
        try:
            os.environ['UPDATE_SIGNING_KEY'] = pem.decode('ascii').replace('\n', '\\n')
            assert load_key(None) == pem, '环境变量里的转义换行没处理'
            del os.environ['UPDATE_SIGNING_KEY']
            try:
                load_key(None)
            except UpdateError:
                pass
            else:
                raise AssertionError('没有私钥也不报错')
        finally:
            if saved is not None:
                os.environ['UPDATE_SIGNING_KEY'] = saved
        try:
            load_key(str(Path(tmp) / 'missing.pem'))
        except UpdateError:
            pass
        else:
            raise AssertionError('私钥文件不存在也不报错')
        bad_path = Path(tmp) / 'bad.pem'
        bad_path.write_bytes(b'not a pem')
        try:
            load_key(str(bad_path))
        except UpdateError:
            pass
        else:
            raise AssertionError('坏私钥内容也不报错')

    # 清单校验
    good_sha = 'a' * 64
    manifest = {
        'format': FORMAT,
        'version': '0.8.2',
        'tag': 'v0.8.2',
        'exe': {'size': 1, 'sha256': good_sha},
        'packages': [
            {'kind': 'patch', 'from': good_sha, 'name': 'a.wtfmpatch', 'size': 1, 'sha256': good_sha},
            {'kind': 'zip', 'name': 'a.zip', 'size': 1, 'sha256': good_sha},
        ],
        'chain': [{'tag': 'v0.8.1', 'name': 'b.wtfmpatch', 'size': 1, 'sha256': good_sha,
                   'from': good_sha, 'to': good_sha, 'toSize': 1}],
    }
    check_manifest(manifest)
    check_manifest({key: value for key, value in manifest.items() if key != 'chain'})

    def broken(mutate):
        bad = json.loads(json.dumps(manifest))
        mutate(bad)
        return bad

    bad_manifests = {
        'format 不是 1': broken(lambda m: m.update(format=2)),
        '缺 format': broken(lambda m: m.pop('format')),
        '缺 tag': broken(lambda m: m.pop('tag')),
        '缺 exe': broken(lambda m: m.pop('exe')),
        'exe 大小是 0': broken(lambda m: m['exe'].update(size=0)),
        'exe 超过 512 MiB': broken(lambda m: m['exe'].update(size=MAX_BYTES + 1)),
        'sha 大写': broken(lambda m: m['exe'].update(sha256=good_sha.upper())),
        'sha 太短': broken(lambda m: m['exe'].update(sha256='abc')),
        '没有 zip': broken(lambda m: m['packages'].pop()),
        '两个 zip': broken(lambda m: m['packages'].append(dict(manifest['packages'][1]))),
        '文件名带斜杠': broken(lambda m: m['packages'][1].update(name='dir/a.zip')),
        '文件名带反斜杠': broken(lambda m: m['packages'][1].update(name='dir\\a.zip')),
        '文件名是 ..': broken(lambda m: m['packages'][1].update(name='..')),
        '未知 kind': broken(lambda m: m['packages'][0].update(kind='tar')),
        '补丁缺 from': broken(lambda m: m['packages'][0].pop('from')),
        '漏掉合法大小判断的补丁': broken(lambda m: m['packages'][0].update(size=MAX_BYTES + 1)),
        'zip 超过 512 MiB': broken(lambda m: m['packages'][1].update(size=MAX_BYTES + 1)),
        'packages 不是数组': broken(lambda m: m.update(packages={})),
        'chain 不是数组': broken(lambda m: m.update(chain={})),
        'chain 里不是对象': broken(lambda m: m.update(chain=['x'])),
        'chain 标签带路径': broken(lambda m: m['chain'][0].update(tag='../v1')),
        'chain 文件名带路径': broken(lambda m: m['chain'][0].update(name='a/b')),
        'chain 大小是 0': broken(lambda m: m['chain'][0].update(size=0)),
        'chain toSize 超过 512 MiB': broken(lambda m: m['chain'][0].update(toSize=MAX_BYTES + 1)),
        **{f'chain 缺 {key}': broken(lambda m, key=key: m['chain'][0].pop(key)) for key in CHAIN_KEYS},
    }
    for name, bad in bad_manifests.items():
        try:
            check_manifest(bad)
        except UpdateError:
            pass
        else:
            raise AssertionError(f'坏清单没被拦住：{name}')

    # 往回接：同一个 from 只留合计最小的路，到 zip 大小为止，接不上和绕回来的不要
    def link(start: str, end: str, size: int) -> dict:
        return {'from': start, 'to': end, 'size': size}

    history = [link('a', 'c', 50), link('b', 'c', 10), link('a', 'b', 10), link('c', 'a', 1),
               link('z', 'y', 1), link('far', 'a', 65)]
    assert build_chain(history, 'c', 15, 101) == [history[1], history[2], history[5]]
    assert build_chain(history, 'c', 15, 100) == [history[1], history[2]], '合计等于 zip 的不该列'
    assert build_chain([], 'c', 15, 100) == []

    # 小数据走一遍完整的 build 流程（临时密钥，临时换掉模块里的内置公钥）
    import zipfile

    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        key_path = root / 'key.pem'
        key_path.write_bytes(pem)
        exe_name = 'WTFMinecraftLauncher-v0.9.9.exe'
        zip_name = 'WTFMinecraftLauncher-v0.9.9.zip'
        exe = root / exe_name
        exe.write_bytes(b'new launcher ' * 200)
        old_exe = root / 'WTFMinecraftLauncher-v0.9.8.exe'
        old_exe.write_bytes(b'old launcher ' * 200)
        zip_path = root / zip_name
        with zipfile.ZipFile(zip_path, 'w') as archive:
            archive.write(exe, exe_name)
        out = root / 'out'
        published_path = root / 'published.txt'
        published_path.write_text('v0.9.8/old.wtfmpatch\nv0.9.7/older.wtfmpatch\n', 'utf-8')

        def make_args(**over):
            base = dict(tag='v0.9.9', exe=str(exe), zip=str(zip_path), old=f'v0.9.8={old_exe}',
                        old_manifest=None, published=str(published_path), out=str(out), key_file=str(key_path), public_key=None)
            base.update(over)
            return argparse.Namespace(**base)

        module = sys.modules[__name__]
        saved_public = module.PUBLIC_KEY
        module.PUBLIC_KEY = temp_public
        try:
            assert cmd_build(make_args()) == 0
            manifest = json.loads((out / 'update.json').read_text('utf-8'))
            check_manifest(manifest)
            assert manifest['version'] == '0.9.9' and manifest['tag'] == 'v0.9.9'
            assert manifest['exe']['sha256'] == hashlib.sha256(exe.read_bytes()).hexdigest()
            assert [p['kind'] for p in manifest['packages']] == ['patch', 'zip']
            assert manifest['packages'][0]['from'] == hashlib.sha256(old_exe.read_bytes()).hexdigest()
            assert manifest['packages'][1]['sha256'] == hashlib.sha256(zip_path.read_bytes()).hexdigest()
            verify_bytes((out / 'update.json').read_bytes(),
                         (out / 'update.json.sig').read_text('ascii'), temp_public)
            patch_file = out / manifest['packages'][0]['name']
            assert apply_patch(patch_file.read_bytes(), old_exe.read_bytes()) == exe.read_bytes()
            assert manifest['chain'] == []
            # 旧 exe 和当前相同、或没有旧版：只剩 zip
            for old in (f'v0.9.8={exe}', None):
                assert cmd_build(make_args(old=old)) == 0
                manifest = json.loads((out / 'update.json').read_text('utf-8'))
                assert [p['kind'] for p in manifest['packages']] == ['zip'] and manifest['chain'] == []

            # 上一版清单里有一份自己的补丁和一份更早的，两份都接进来
            old_sha = hashlib.sha256(old_exe.read_bytes()).hexdigest()
            earlier = {'tag': 'v0.9.7', 'name': 'older.wtfmpatch', 'size': 9, 'sha256': good_sha,
                       'from': 'b' * 64, 'to': 'c' * 64, 'toSize': 7}
            previous = {
                'format': FORMAT, 'version': '0.9.8', 'tag': 'v0.9.8',
                'exe': {'size': old_exe.stat().st_size, 'sha256': old_sha},
                'packages': [
                    {'kind': 'patch', 'from': 'c' * 64, 'name': 'old.wtfmpatch', 'size': 8, 'sha256': good_sha},
                    {'kind': 'zip', 'name': 'old.zip', 'size': 99, 'sha256': good_sha}],
                'chain': [earlier],
            }
            previous_path = root / 'previous' / 'update.json'
            previous_path.parent.mkdir()
            signature_path = previous_path.with_name('update.json.sig')

            def chain_after(content: dict, signer: bytes = pem, public: str = temp_public) -> list:
                raw = json.dumps(content).encode('utf-8')
                previous_path.write_bytes(raw)
                signature_path.write_text(sign_bytes(raw, signer, public) + '\n', 'ascii')
                return built_chain()

            def built_chain() -> list:
                assert cmd_build(make_args(old_manifest=str(previous_path))) == 0
                built = json.loads((out / 'update.json').read_text('utf-8'))
                assert [p['kind'] for p in built['packages']] == ['patch', 'zip']
                return built['chain']

            assert built_chain() == [], '没有上一版清单时 chain 要留空'
            own = {'tag': 'v0.9.8', 'name': 'old.wtfmpatch', 'size': 8, 'sha256': good_sha,
                   'from': 'c' * 64, 'to': old_sha, 'toSize': old_exe.stat().st_size}
            assert chain_after(previous) == [own, earlier]
            # 发布页上删掉的不收；各按自己的标签查，别的版本有同名文件不算
            published_path.write_text('v0.9.8/old.wtfmpatch\nv0.9.8/older.wtfmpatch\n', 'utf-8')
            assert built_chain() == [own], '发布页上已经删掉的补丁不能列进 chain'
            published_path.write_text('v0.9.7/old.wtfmpatch\nv0.9.7/older.wtfmpatch\n', 'utf-8')
            assert built_chain() == [], '中间断开后，更早的那份接不到本版，也不能列'
            published_path.write_text('v0.9.8/old.wtfmpatch\nv0.9.7/older.wtfmpatch\n', 'utf-8')
            other_key = ec.generate_private_key(ec.SECP256R1()).private_bytes(
                serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
            assert chain_after(previous, other_key, '') == [], '别的密钥签的清单不能用'
            assert chain_after(dict(previous, tag='v0.9.6')) == [], '别的版本的清单不能用'
            assert chain_after(dict(previous, exe={'size': 1, 'sha256': good_sha})) == [], 'exe 换过的清单不能用'
            assert chain_after(dict(previous, packages=[])) == [], '不合格式的清单不能用'
            signature_path.unlink()
            assert built_chain() == [], '没有签名的清单不能用'
            # 坏输入：标签和文件名对不上、zip 里没有本版 exe、私钥和公钥不是一对
            for over in (dict(tag='v0.9.8'), dict(old='v0.9.9=' + str(old_exe)),
                         dict(old_manifest=str(previous_path), published=None),
                         dict(zip=str(zip_path.with_name('other.zip')))):
                try:
                    cmd_build(make_args(**over))
                except UpdateError:
                    pass
                else:
                    raise AssertionError(f'坏输入没被拦住：{over}')
            wrong_zip = root / zip_name
            with zipfile.ZipFile(wrong_zip, 'w') as archive:
                archive.writestr(exe_name, b'something else')
            try:
                cmd_build(make_args())
            except UpdateError:
                pass
            else:
                raise AssertionError('zip 里的 exe 内容不对也没报错')
            with zipfile.ZipFile(wrong_zip, 'w') as archive:
                archive.writestr('somewhere/else.exe', exe.read_bytes())
            try:
                cmd_build(make_args())
            except UpdateError:
                pass
            else:
                raise AssertionError('zip 里没有本版 exe 也没报错')
        finally:
            module.PUBLIC_KEY = saved_public

    print('make_update.py selftest 通过：LZMS、补丁还原、坏补丁、签名、私钥来源、清单校验、接力、完整 build')


def main(argv: list[str] | None = None) -> int:
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, 'reconfigure'):
            stream.reconfigure(encoding='utf-8', errors='replace')
    parser = argparse.ArgumentParser(description='构建 WTFML 启动器的自动更新文件')
    sub = parser.add_subparsers(dest='command', required=True)
    build = sub.add_parser('build', help='做补丁、写清单并签名')
    build.add_argument('--tag', required=True, help='本次发版的标签，如 v0.8.2')
    build.add_argument('--exe', required=True, help='本版 exe')
    build.add_argument('--zip', required=True, help='本版 zip')
    build.add_argument('--old', metavar='TAG=FILE', help='上一个正式版的 exe，不给就不做补丁')
    build.add_argument('--old-manifest', metavar='FILE',
                       help='上一个正式版的 update.json，同目录要有 update.json.sig；用来接上以前的补丁')
    build.add_argument('--published', metavar='FILE',
                       help='各版发布页现有的附件，一行一个 标签/文件名；chain 只收还在的补丁')
    build.add_argument('--out', required=True, help='产物目录')
    build.add_argument('--key-file', help='私钥 PEM 路径，不给就读 UPDATE_SIGNING_KEY')
    build.add_argument('--public-key', metavar='HEX',
                       help='仅供测试：用这串 X||Y 十六进制公钥做检查，不给就用内置公钥')
    sub.add_parser('selftest', help='自检：还原、签名、坏输入')
    args = parser.parse_args(argv)
    try:
        if args.command == 'selftest':
            cmd_selftest()
            return 0
        if args.command == 'build':
            return cmd_build(args)
    except UpdateError as exc:
        print(f'错误：{exc}', file=sys.stderr)
        return 1
    return 2


if __name__ == '__main__':
    sys.exit(main())
