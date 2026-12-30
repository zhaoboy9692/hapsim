#!/usr/bin/env python3
"""HAP / HSP / .app package parser, Restool resources.index decoder,
CodeProtect encryption detector, multi-HSP dependency graph resolver,
and workspace extractor for hapsim.

Zero external dependencies (Python 3 stdlib only).
"""

from __future__ import annotations

import json
import os
import shutil
import struct
import zipfile
import zlib
from dataclasses import dataclass, field, asdict
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


PANDA_MAGIC = b"PANDA\x00\x00\x00"
HCIF_MAGIC = b"HCIF"

# OpenHarmony Restool Resource Type IDs (subset used for metadata/icons)
RES_TYPE_NAMES = {
    0: "element",
    1: "raw",
    2: "integer",
    3: "string",
    4: "strarray",
    5: "intarray",
    6: "boolean",
    7: "solid_xml",
    8: "theme",
    9: "string",      # Restool v6 string
    10: "float",
    11: "plural",
    12: "pattern",
    13: "graphic",
    14: "color",      # Restool v6 color
    15: "boolean",
    16: "integer",
    17: "float",
    18: "strarray",
    19: "media",      # Restool v6 media
    20: "profile",
    21: "symbol",
}

# Restool key param types
KEY_TYPE_LANGUAGE = 0
KEY_TYPE_REGION = 1
KEY_TYPE_RESOLUTION = 2
KEY_TYPE_DIRECTION = 3
KEY_TYPE_DEVICETYPE = 4
KEY_TYPE_SCRIPT = 5
KEY_TYPE_COLORMODE = 6
KEY_TYPE_MCC = 7
KEY_TYPE_MNC = 8
KEY_TYPE_INPUTDEVICE = 9


@dataclass
class ResourceEntry:
    res_id: int
    res_type: int
    name: str
    value: str
    qualifiers: Tuple[Tuple[int, int], ...] = ()


class ResourceIndex:
    """Parser for OpenHarmony Restool binary `resources.index`."""

    def __init__(self, version: str = "", entries: Optional[List[ResourceEntry]] = None):
        self.version = version
        self.entries: List[ResourceEntry] = entries or []
        self._by_id: Dict[int, List[ResourceEntry]] = {}
        self._by_name: Dict[str, List[ResourceEntry]] = {}
        for e in self.entries:
            self._by_id.setdefault(e.res_id, []).append(e)
            self._by_name.setdefault(e.name, []).append(e)

    @classmethod
    def _parse_v2(cls, data: bytes, version: str) -> "ResourceIndex":
        if len(data) < 140:
            return cls(version=version)
        _file_size, key_count, _extra = struct.unpack_from("<III", data, 128)
        off = 140
        key_params: Dict[int, Tuple[Tuple[int, int], ...]] = {}
        for _ in range(key_count):
            if off + 12 > len(data) or data[off : off + 4] != b"KEYS":
                break
            kid, param_count = struct.unpack_from("<II", data, off + 4)
            off += 12
            params: List[Tuple[int, int]] = []
            for _ in range(param_count):
                if off + 8 > len(data):
                    break
                kt, kv = struct.unpack_from("<II", data, off)
                off += 8
                params.append((kt, kv))
            key_params[kid] = tuple(params)

        if off + 16 > len(data) or data[off : off + 4] != b"IDSS":
            return cls(version=version)
        idss_size, group_count, _total = struct.unpack_from("<III", data, off + 4)
        end_idss = min(len(data), off + idss_size)
        off += 16

        entries: List[ResourceEntry] = []
        for _ in range(group_count):
            if off + 12 > end_idss:
                break
            rtype, gsize, gcnt = struct.unpack_from("<III", data, off)
            goff = off + 12
            next_group = off + gsize
            for _ in range(gcnt):
                if goff + 12 > end_idss:
                    break
                rid, doff, nlen = struct.unpack_from("<III", data, goff)
                goff += 12
                if goff + nlen > end_idss:
                    break
                name = data[goff : goff + nlen].rstrip(b"\x00").decode("utf-8", "replace")
                goff += nlen
                if doff + 12 <= len(data):
                    _drid, _rsize, vcnt = struct.unpack_from("<III", data, doff)
                    voff = doff + 12
                    for _ in range(min(vcnt, 64)):
                        if voff + 8 > len(data):
                            break
                        kid, soff = struct.unpack_from("<II", data, voff)
                        voff += 8
                        if soff + 2 <= len(data):
                            slen = struct.unpack_from("<H", data, soff)[0]
                            if soff + 2 + slen <= len(data):
                                val = data[soff + 2 : soff + 2 + slen].rstrip(b"\x00").decode("utf-8", "replace")
                                entries.append(ResourceEntry(rid, rtype, name, val, key_params.get(kid, ())))
            off = next_group if next_group > off else goff
        return cls(version=version, entries=entries)

    @classmethod
    def parse(cls, data: bytes) -> "ResourceIndex":
        if len(data) < 136:
            return cls()
        version = data[:128].split(b"\x00", 1)[0].decode("utf-8", "replace").strip()
        if version.startswith("RestoolV2") or (len(data) >= 144 and data[136:140] != b"KEYS" and data[140:144] == b"KEYS"):
            return cls._parse_v2(data, version)
        _file_size, key_count = struct.unpack_from("<II", data, 128)
        off = 136
        keys: List[Tuple[int, Tuple[Tuple[int, int], ...]]] = []
        for _ in range(key_count):
            if off + 12 > len(data):
                break
            tag = data[off : off + 4]
            if tag != b"KEYS":
                break
            koff, param_count = struct.unpack_from("<II", data, off + 4)
            off += 12
            params: List[Tuple[int, int]] = []
            for _ in range(param_count):
                if off + 8 > len(data):
                    break
                kt, kv = struct.unpack_from("<II", data, off)
                off += 8
                params.append((kt, kv))
            keys.append((koff, tuple(params)))

        entries: List[ResourceEntry] = []
        for koff, params in keys:
            if koff + 8 > len(data) or data[koff : koff + 4] != b"IDSS":
                continue
            cnt = struct.unpack_from("<I", data, koff + 4)[0]
            poff = koff + 8
            for _ in range(cnt):
                if poff + 8 > len(data):
                    break
                rid, roff = struct.unpack_from("<II", data, poff)
                poff += 8
                if roff + 16 > len(data):
                    continue
                _rsize, rtype, _r_id, vlen = struct.unpack_from("<IIIH", data, roff)
                v_start = roff + 14
                v_end = v_start + vlen
                if v_end + 2 > len(data):
                    continue
                val = data[v_start:v_end].rstrip(b"\x00").decode("utf-8", "replace")
                nlen = struct.unpack_from("<H", data, v_end)[0]
                n_start = v_end + 2
                n_end = n_start + nlen
                if n_end > len(data):
                    continue
                name = data[n_start:n_end].rstrip(b"\x00").decode("utf-8", "replace")
                entries.append(ResourceEntry(rid, rtype, name, val, params))
        return cls(version=version, entries=entries)

    def _pick_best(self, cands: List[ResourceEntry], prefer_dark: bool = False) -> Optional[ResourceEntry]:
        if not cands:
            return None
        # Prefer default (empty qualifiers) unless dark is explicitly requested.
        def score(e: ResourceEntry) -> Tuple[int, int]:
            if not e.qualifiers:
                return (0 if not prefer_dark else 1, 0)
            qmap = dict(e.qualifiers)
            if prefer_dark and qmap.get(KEY_TYPE_COLORMODE) == 0:
                return (0, len(e.qualifiers))
            # Prefer zh_CN if no default entry exists
            is_zh = qmap.get(KEY_TYPE_LANGUAGE) in (0x7A68, 0x687A)  # 'zh'
            return (1 if is_zh else 2, len(e.qualifiers))

        return min(cands, key=score)

    def resolve_id(self, res_id: Optional[int], prefer_dark: bool = False) -> Optional[str]:
        if res_id is None:
            return None
        e = self._pick_best(self._by_id.get(res_id, []), prefer_dark=prefer_dark)
        return e.value if e else None

    def resolve_ref(self, ref: Optional[str], res_id: Optional[int] = None, prefer_dark: bool = False) -> Optional[str]:
        val = self.resolve_id(res_id, prefer_dark=prefer_dark)
        if val is not None:
            return val
        if not ref:
            return None
        if ref.startswith("$") and ":" in ref:
            _, name = ref.split(":", 1)
            e = self._pick_best(self._by_name.get(name, []), prefer_dark=prefer_dark)
            if e:
                return e.value
        return ref


@dataclass
class NativeLibInfo:
    path: str           # e.g. libs/arm64-v8a/libfoo.so
    name: str           # e.g. libfoo.so
    abi: str            # e.g. arm64-v8a
    size: int
    compressed_size: int


@dataclass
class EncryptionInfo:
    status: str         # plaintext | decrypted | encrypted_codeprotect | encrypted_unknown | no_abc
    has_abc: bool = False
    abc_size: int = 0
    abc_version: str = ""
    abc_num_classes: int = 0
    has_encrypt_metadata: bool = False
    encrypt_region_offset: int = 0
    encrypt_region_length: int = 0
    class_table_valid: bool = False
    checksum_verified: Optional[bool] = None
    detail: str = ""


@dataclass
class AbilityInfo:
    name: str
    src_entry: str = ""
    label_ref: str = ""
    label: str = ""
    icon_ref: str = ""
    icon_path: str = ""
    exported: bool = False
    launch_type: str = ""
    orientation: str = ""
    is_main: bool = False
    skills: List[Dict[str, Any]] = field(default_factory=list)


@dataclass
class DependencyRef:
    bundle_name: str
    module_name: str
    version_code: int = 0


@dataclass
class HapModuleInfo:
    source_path: str
    source_kind: str        # hap | hsp | app_member | unpacked_dir
    bundle_name: str
    app_label_ref: str
    app_label: str
    app_icon_ref: str
    app_icon_path: str
    version_name: str
    version_code: int
    vendor: str
    min_api_version: int
    target_api_version: int
    compile_sdk_version: str
    module_name: str
    module_type: str        # entry | feature | shared
    package_name: str
    main_element: str
    src_entry: str
    pages_ref: str
    pages: List[str]
    device_types: List[str]
    virtual_machine: str
    compile_mode: str
    abilities: List[AbilityInfo]
    dependencies: List[DependencyRef]
    permissions: List[str]
    native_libs: List[NativeLibInfo]
    native_lib_dirs: List[str]
    encryption: EncryptionInfo
    resource_count: int
    restool_version: str
    frameworks_detected: List[str]
    file_size: int
    icon_bytes_hint: str = ""  # inner path to best PNG/WebP icon inside archive
    member_in_app: str = ""    # if loaded from a .app archive


@dataclass
class AppBundle:
    input_path: str
    bundle_name: str
    app_label: str
    version_name: str
    version_code: int
    entry_module: Optional[str]
    main_ability: Optional[str]
    modules: Dict[str, HapModuleInfo]
    load_order: List[str]
    missing_dependencies: List[Dict[str, str]]
    skipped_duplicates: List[Dict[str, str]]
    total_so_count: int
    all_plaintext: bool
    encryption_summary: Dict[str, str]
    frameworks_detected: List[str]

    def to_dict(self) -> Dict[str, Any]:
        return asdict(self)

    def get_entry(self) -> Optional[HapModuleInfo]:
        if self.entry_module and self.entry_module in self.modules:
            return self.modules[self.entry_module]
        for m in self.modules.values():
            if m.module_type == "entry":
                return m
        return next(iter(self.modules.values()), None)


def _normalize_zip_resource_path(val: Optional[str], module_name: str, names_set: set[str]) -> str:
    if not val:
        return ""
    if val in names_set:
        return val
    # Restool values often carry "<moduleName>/resources/..." while archive entries are "resources/..."
    prefix = f"{module_name}/"
    if val.startswith(prefix):
        stripped = val[len(prefix) :]
        if stripped in names_set:
            return stripped
    idx = val.find("resources/")
    if idx >= 0:
        sub = val[idx:]
        if sub in names_set:
            return sub
    return val


def _resolve_icon_asset(
    read_entry,
    names_set: set[str],
    res_index: ResourceIndex,
    icon_ref: str,
    icon_id: Optional[int],
    module_name: str,
) -> Tuple[str, str]:
    """Return (resolved_resource_path, best_raster_icon_inner_path)."""
    raw_path = res_index.resolve_ref(icon_ref, icon_id) or ""
    norm = _normalize_zip_resource_path(raw_path, module_name, names_set)
    best_img = ""

    def is_raster(p: str) -> bool:
        lp = p.lower()
        return lp.endswith((".png", ".webp", ".jpg", ".jpeg"))

    if norm and norm in names_set:
        if is_raster(norm):
            best_img = norm
        elif norm.endswith(".json"):
            # HarmonyOS layered_image.json: {"layered-image": {"background": "$media:...", "foreground": "$media:..."}}
            try:
                layer_obj = json.loads(read_entry(norm).decode("utf-8", "replace"))
                li = layer_obj.get("layered-image") or layer_obj.get("layered_image") or {}
                for key in ("foreground", "background"):
                    ref = li.get(key)
                    if ref:
                        sub_val = res_index.resolve_ref(ref)
                        sub_norm = _normalize_zip_resource_path(sub_val, module_name, names_set)
                        if sub_norm in names_set and is_raster(sub_norm):
                            best_img = sub_norm
                            break
            except Exception:
                pass

    if not best_img:
        for fallback in ("app_icon", "icon", "layered_image", "app_icon_foreground"):
            fv = res_index.resolve_ref(f"$media:{fallback}")
            fn = _normalize_zip_resource_path(fv, module_name, names_set)
            if fn in names_set and is_raster(fn):
                best_img = fn
                break
    return norm, best_img


def _parse_hcif_metadata(meta_bytes: bytes) -> Tuple[int, int]:
    """Parse encrypt/metadata.info (HCIF format) -> (region_offset, region_length)."""
    if len(meta_bytes) < 60 or meta_bytes[:4] != HCIF_MAGIC:
        return (0, 0)
    # Empirically observed across HarmonyOS NEXT CodeProtect HAPs:
    # bytes [52:56] = encrypted start offset (usually 0x3c = 60, right after PANDA header),
    # bytes [56:60] = encrypted region byte length.
    enc_off, enc_len = struct.unpack_from("<II", meta_bytes, 52)
    return (enc_off, enc_len)


def _inspect_abc_encryption(
    abc_reader,
    abc_size: int,
    has_encrypt_meta: bool,
    enc_off: int,
    enc_len: int,
    verify_checksum: bool = True,
) -> EncryptionInfo:
    if abc_size <= 0:
        return EncryptionInfo(
            status="no_abc",
            has_abc=False,
            has_encrypt_metadata=has_encrypt_meta,
            detail="No ets/modules.abc found",
        )

    header = abc_reader(0, 60)
    if len(header) < 60:
        return EncryptionInfo(
            status="encrypted_unknown",
            has_abc=True,
            abc_size=abc_size,
            has_encrypt_metadata=has_encrypt_meta,
            detail=f"Truncated abc header ({len(header)} bytes)",
        )

    magic = header[:8]
    if magic != PANDA_MAGIC:
        return EncryptionInfo(
            status="encrypted_unknown",
            has_abc=True,
            abc_size=abc_size,
            has_encrypt_metadata=has_encrypt_meta,
            encrypt_region_offset=enc_off,
            encrypt_region_length=enc_len,
            detail=f"Non-PANDA magic: {magic!r}",
        )

    hdr_cksum = struct.unpack_from("<I", header, 8)[0]
    ver = ".".join(str(b) for b in header[12:16])
    fsize, _foff, _fsz, ncls, clsoff = struct.unpack_from("<IIIII", header, 16)

    sample_count = min(16, ncls)
    class_valid = False
    if fsize == abc_size and ncls > 0 and clsoff + sample_count * 4 <= abc_size:
        tbl_bytes = abc_reader(clsoff, sample_count * 4)
        if len(tbl_bytes) == sample_count * 4:
            offs = struct.unpack_from(f"<{sample_count}I", tbl_bytes, 0)
            # In plaintext Panda ABC, class_idx table contains valid file offsets < fsize.
            class_valid = all(60 <= o < fsize for o in offs)
    elif fsize == abc_size and ncls == 0:
        class_valid = True

    cksum_ok: Optional[bool] = None
    if verify_checksum:
        full_abc = abc_reader(0, abc_size)
        if len(full_abc) >= 12:
            cksum_ok = (zlib.adler32(full_abc[12:]) & 0xFFFFFFFF) == hdr_cksum

    # Strict rule: magic == PANDA\0\0\0 && adler32(abc[12:]) == u32le(abc[8:12]) && valid class table
    is_plain = (cksum_ok is True) and class_valid if verify_checksum else class_valid
    if is_plain:
        status = "decrypted" if has_encrypt_meta else "plaintext"
        detail = (
            f"PANDA v{ver}, {ncls} classes, class_table=OK, adler32={'OK' if cksum_ok else 'skipped'}"
            + (" (originally CodeProtect-wrapped, now decrypted)" if has_encrypt_meta else "")
        )
    else:
        status = "encrypted_codeprotect"
        detail = (
            f"PANDA header v{ver} present, but payload is ciphertext "
            f"(class_table_valid={class_valid}, adler32={cksum_ok}, clsoff=0x{clsoff:x})"
            + (f" [HCIF 0x{enc_off:x}+{enc_len}]" if has_encrypt_meta else "")
        )

    return EncryptionInfo(
        status=status,
        has_abc=True,
        abc_size=abc_size,
        abc_version=ver,
        abc_num_classes=ncls,
        has_encrypt_metadata=has_encrypt_meta,
        encrypt_region_offset=enc_off,
        encrypt_region_length=enc_len,
        class_table_valid=class_valid,
        checksum_verified=cksum_ok,
        detail=detail,
    )


def _detect_frameworks(native_libs: List[NativeLibInfo], names_set: set[str], module_json: Dict[str, Any]) -> List[str]:
    found = set()
    mod = module_json.get("module", {})
    if mod.get("compileMode") == "esmodule" or "ets/modules.abc" in names_set:
        found.add("ArkTS/ArkUI")
    lib_names = {lib.name.lower() for lib in native_libs}
    for ln in lib_names:
        if "flutter" in ln:
            found.add("Flutter")
        if "rnoh" in ln or "react_nativemodule" in ln or "hermes" in ln or "jsi" in ln:
            found.add("ReactNative-OHOS")
        if "cangjie" in ln or ln.startswith("libcj"):
            found.add("Cangjie")
        if "taro" in ln:
            found.add("Taro")
        if "xlog" in ln or "mmkv" in ln:
            found.add("Commercial-Native-SDK")
    if any("flutter_assets" in n for n in names_set):
        found.add("Flutter")
    if any("web" in p.lower() for p in mod.get("requestPermissions", []) if isinstance(p, str)):
        pass
    return sorted(found)


def _parse_single_module_from_zip(
    zf: zipfile.ZipFile,
    source_path: str,
    source_kind: str,
    file_size: int,
    verify_checksum: bool = True,
    member_in_app: str = "",
) -> HapModuleInfo:
    infolist = zf.infolist()
    names_set = {zi.filename for zi in infolist}
    if "module.json" not in names_set:
        raise ValueError(f"Archive has no module.json: {source_path}")

    mj = json.loads(zf.read("module.json").decode("utf-8", "replace"))
    app = mj.get("app", {})
    mod = mj.get("module", {})

    res_index = ResourceIndex()
    if "resources.index" in names_set:
        try:
            res_index = ResourceIndex.parse(zf.read("resources.index"))
        except Exception:
            res_index = ResourceIndex()

    bundle_name = app.get("bundleName", "")
    module_name = mod.get("name", "")
    module_type = mod.get("type", "entry")
    main_element = mod.get("mainElement", "")

    app_label_ref = app.get("label", "")
    app_label = res_index.resolve_ref(app_label_ref, app.get("labelId")) or bundle_name
    app_icon_ref = app.get("icon", "")
    app_icon_path, best_icon_img = _resolve_icon_asset(
        zf.read, names_set, res_index, app_icon_ref, app.get("iconId"), module_name
    )

    # Parse pages profile (e.g. "$profile:main_pages" -> resources/base/profile/main_pages.json)
    pages_ref = mod.get("pages", "")
    pages: List[str] = []
    if pages_ref:
        p_val = res_index.resolve_ref(pages_ref)
        p_norm = _normalize_zip_resource_path(p_val, module_name, names_set)
        if not p_norm or p_norm not in names_set:
            if pages_ref.startswith("$profile:"):
                cand = f"resources/base/profile/{pages_ref.split(':', 1)[1]}.json"
                if cand in names_set:
                    p_norm = cand
        if p_norm in names_set:
            try:
                p_obj = json.loads(zf.read(p_norm).decode("utf-8", "replace"))
                if isinstance(p_obj, dict) and isinstance(p_obj.get("src"), list):
                    pages = [str(x) for x in p_obj["src"]]
            except Exception:
                pass

    abilities: List[AbilityInfo] = []
    for ab in mod.get("abilities", []):
        ab_name = ab.get("name", "")
        ab_label_ref = ab.get("label", "")
        ab_label = res_index.resolve_ref(ab_label_ref, ab.get("labelId")) or ab_name
        ab_icon_ref = ab.get("icon", "")
        ab_icon_path, ab_best = _resolve_icon_asset(
            zf.read, names_set, res_index, ab_icon_ref, ab.get("iconId"), module_name
        )
        if not best_icon_img and ab_best:
            best_icon_img = ab_best
        skills = ab.get("skills", []) or []
        is_home = False
        for sk in skills:
            actions = sk.get("actions", []) or []
            entities = sk.get("entities", []) or []
            if "action.system.home" in actions or "entity.system.home" in entities:
                is_home = True
        abilities.append(
            AbilityInfo(
                name=ab_name,
                src_entry=ab.get("srcEntry", ""),
                label_ref=ab_label_ref,
                label=ab_label,
                icon_ref=ab_icon_ref,
                icon_path=ab_icon_path,
                exported=bool(ab.get("exported", False)),
                launch_type=ab.get("launchType", "singleton"),
                orientation=ab.get("orientation", "unspecified"),
                is_main=(ab_name == main_element) or is_home,
                skills=skills,
            )
        )

    deps: List[DependencyRef] = []
    for dep in mod.get("dependencies", []) or []:
        if isinstance(dep, dict):
            deps.append(
                DependencyRef(
                    bundle_name=dep.get("bundleName") or bundle_name,
                    module_name=dep.get("moduleName", ""),
                    version_code=int(dep.get("versionCode", 0) or 0),
                )
            )

    perms: List[str] = []
    for rp in mod.get("requestPermissions", []) or []:
        if isinstance(rp, dict) and rp.get("name"):
            perms.append(str(rp["name"]))
        elif isinstance(rp, str):
            perms.append(rp)

    native_libs: List[NativeLibInfo] = []
    native_dirs_set: set[str] = set()
    for zi in infolist:
        if zi.filename.startswith("libs/") and zi.filename.endswith(".so"):
            parts = zi.filename.split("/")
            abi = parts[1] if len(parts) >= 3 else "unknown"
            parent_dir = "/".join(parts[:-1])
            if parent_dir:
                native_dirs_set.add(parent_dir)
            native_libs.append(
                NativeLibInfo(
                    path=zi.filename,
                    name=parts[-1],
                    abi=abi,
                    size=zi.file_size,
                    compressed_size=zi.compress_size,
                )
            )
    native_libs.sort(key=lambda x: (x.abi, x.path))
    native_lib_dirs = sorted(native_dirs_set)

    has_meta = "encrypt/metadata.info" in names_set
    enc_off, enc_len = (0, 0)
    if has_meta:
        enc_off, enc_len = _parse_hcif_metadata(zf.read("encrypt/metadata.info"))

    if "ets/modules.abc" in names_set:
        abc_zi = zf.getinfo("ets/modules.abc")
        abc_cache: Dict[str, bytes] = {}

        def abc_reader(offset: int, length: int) -> bytes:
            # Fast path for stored entries (no decompression needed)
            if abc_zi.compress_type == zipfile.ZIP_STORED and not verify_checksum and zf.fp is not None:
                # Read via zipfile.open if small/seekable
                with zf.open(abc_zi, "r") as stream:
                    if offset > 0:
                        stream.seek(offset)
                    return stream.read(length)
            if "full" not in abc_cache:
                abc_cache["full"] = zf.read(abc_zi)
            return abc_cache["full"][offset : offset + length]

        enc_info = _inspect_abc_encryption(
            abc_reader, abc_zi.file_size, has_meta, enc_off, enc_len, verify_checksum=verify_checksum
        )
    else:
        enc_info = EncryptionInfo(
            status="no_abc",
            has_abc=False,
            has_encrypt_metadata=has_meta,
            encrypt_region_offset=enc_off,
            encrypt_region_length=enc_len,
            detail="No ets/modules.abc in module",
        )

    frameworks = _detect_frameworks(native_libs, names_set, mj)

    return HapModuleInfo(
        source_path=source_path,
        source_kind=source_kind,
        bundle_name=bundle_name,
        app_label_ref=app_label_ref,
        app_label=app_label,
        app_icon_ref=app_icon_ref,
        app_icon_path=app_icon_path,
        version_name=str(app.get("versionName", "")),
        version_code=int(app.get("versionCode", 0) or 0),
        vendor=str(app.get("vendor", "")),
        min_api_version=int(app.get("minAPIVersion", 0) or 0),
        target_api_version=int(app.get("targetAPIVersion", 0) or 0),
        compile_sdk_version=str(app.get("compileSdkVersion", "")),
        module_name=module_name,
        module_type=module_type,
        package_name=str(mod.get("packageName", "")),
        main_element=main_element,
        src_entry=str(mod.get("srcEntry", "")),
        pages_ref=pages_ref,
        pages=pages,
        device_types=list(mod.get("deviceTypes", []) or []),
        virtual_machine=str(mod.get("virtualMachine", "")),
        compile_mode=str(mod.get("compileMode", "")),
        abilities=abilities,
        dependencies=deps,
        permissions=perms,
        native_libs=native_libs,
        native_lib_dirs=native_lib_dirs,
        encryption=enc_info,
        resource_count=len(res_index.entries),
        restool_version=res_index.version,
        frameworks_detected=frameworks,
        file_size=file_size,
        icon_bytes_hint=best_icon_img,
        member_in_app=member_in_app,
    )


def _parse_unpacked_module_dir(dir_path: Path, verify_checksum: bool = True) -> HapModuleInfo:
    mj_path = dir_path / "module.json"
    if not mj_path.is_file():
        raise ValueError(f"Unpacked module directory lacks module.json: {dir_path}")

    mj = json.loads(mj_path.read_text("utf-8", errors="replace"))
    app = mj.get("app", {})
    mod = mj.get("module", {})

    all_files: Dict[str, Path] = {}
    for root, _, files in os.walk(dir_path):
        for fn in files:
            full = Path(root) / fn
            rel = full.relative_to(dir_path).as_posix()
            all_files[rel] = full
    names_set = set(all_files.keys())

    res_index = ResourceIndex()
    if "resources.index" in all_files:
        try:
            res_index = ResourceIndex.parse(all_files["resources.index"].read_bytes())
        except Exception:
            res_index = ResourceIndex()

    bundle_name = app.get("bundleName", "")
    module_name = mod.get("name", "")
    main_element = mod.get("mainElement", "")
    app_label_ref = app.get("label", "")
    app_label = res_index.resolve_ref(app_label_ref, app.get("labelId")) or bundle_name
    app_icon_ref = app.get("icon", "")
    app_icon_path, best_icon_img = _resolve_icon_asset(
        lambda p: all_files[p].read_bytes(), names_set, res_index, app_icon_ref, app.get("iconId"), module_name
    )

    pages_ref = mod.get("pages", "")
    pages: List[str] = []
    if pages_ref:
        p_val = res_index.resolve_ref(pages_ref)
        p_norm = _normalize_zip_resource_path(p_val, module_name, names_set)
        if p_norm in all_files:
            try:
                p_obj = json.loads(all_files[p_norm].read_text("utf-8", errors="replace"))
                if isinstance(p_obj, dict) and isinstance(p_obj.get("src"), list):
                    pages = [str(x) for x in p_obj["src"]]
            except Exception:
                pass

    abilities: List[AbilityInfo] = []
    for ab in mod.get("abilities", []):
        ab_name = ab.get("name", "")
        ab_label_ref = ab.get("label", "")
        ab_label = res_index.resolve_ref(ab_label_ref, ab.get("labelId")) or ab_name
        ab_icon_ref = ab.get("icon", "")
        ab_icon_path, ab_best = _resolve_icon_asset(
            lambda p: all_files[p].read_bytes(), names_set, res_index, ab_icon_ref, ab.get("iconId"), module_name
        )
        if not best_icon_img and ab_best:
            best_icon_img = ab_best
        abilities.append(
            AbilityInfo(
                name=ab_name,
                src_entry=ab.get("srcEntry", ""),
                label_ref=ab_label_ref,
                label=ab_label,
                icon_ref=ab_icon_ref,
                icon_path=ab_icon_path,
                exported=bool(ab.get("exported", False)),
                launch_type=ab.get("launchType", "singleton"),
                orientation=ab.get("orientation", "unspecified"),
                is_main=(ab_name == main_element),
                skills=ab.get("skills", []) or [],
            )
        )

    deps = [
        DependencyRef(
            bundle_name=d.get("bundleName") or bundle_name,
            module_name=d.get("moduleName", ""),
            version_code=int(d.get("versionCode", 0) or 0),
        )
        for d in (mod.get("dependencies", []) or [])
        if isinstance(d, dict)
    ]
    perms = [
        str(rp["name"]) if isinstance(rp, dict) and rp.get("name") else str(rp)
        for rp in (mod.get("requestPermissions", []) or [])
    ]
    native_libs = []
    native_dirs_set: set[str] = set()
    for rel, full in sorted(all_files.items()):
        if rel.startswith("libs/") and rel.endswith(".so"):
            parts = rel.split("/")
            sz = full.stat().st_size
            parent_dir = "/".join(parts[:-1])
            if parent_dir:
                native_dirs_set.add(parent_dir)
            native_libs.append(NativeLibInfo(rel, parts[-1], parts[1] if len(parts) >= 3 else "unknown", sz, sz))
    native_lib_dirs = sorted(native_dirs_set)

    has_meta = "encrypt/metadata.info" in all_files
    enc_off, enc_len = _parse_hcif_metadata(all_files["encrypt/metadata.info"].read_bytes()) if has_meta else (0, 0)
    if "ets/modules.abc" in all_files:
        abc_path = all_files["ets/modules.abc"]
        abc_sz = abc_path.stat().st_size

        def disk_reader(offset: int, length: int) -> bytes:
            with open(abc_path, "rb") as f:
                f.seek(offset)
                return f.read(length)

        enc_info = _inspect_abc_encryption(disk_reader, abc_sz, has_meta, enc_off, enc_len, verify_checksum)
    else:
        enc_info = EncryptionInfo(status="no_abc", has_abc=False, has_encrypt_metadata=has_meta)

    total_sz = sum(p.stat().st_size for p in all_files.values())
    return HapModuleInfo(
        source_path=str(dir_path),
        source_kind="unpacked_dir",
        bundle_name=bundle_name,
        app_label_ref=app_label_ref,
        app_label=app_label,
        app_icon_ref=app_icon_ref,
        app_icon_path=app_icon_path,
        version_name=str(app.get("versionName", "")),
        version_code=int(app.get("versionCode", 0) or 0),
        vendor=str(app.get("vendor", "")),
        min_api_version=int(app.get("minAPIVersion", 0) or 0),
        target_api_version=int(app.get("targetAPIVersion", 0) or 0),
        compile_sdk_version=str(app.get("compileSdkVersion", "")),
        module_name=module_name,
        module_type=mod.get("type", "entry"),
        package_name=str(mod.get("packageName", "")),
        main_element=main_element,
        src_entry=str(mod.get("srcEntry", "")),
        pages_ref=pages_ref,
        pages=pages,
        device_types=list(mod.get("deviceTypes", []) or []),
        virtual_machine=str(mod.get("virtualMachine", "")),
        compile_mode=str(mod.get("compileMode", "")),
        abilities=abilities,
        dependencies=deps,
        permissions=perms,
        native_libs=native_libs,
        native_lib_dirs=native_lib_dirs,
        encryption=enc_info,
        resource_count=len(res_index.entries),
        restool_version=res_index.version,
        frameworks_detected=_detect_frameworks(native_libs, names_set, mj),
        file_size=total_sz,
        icon_bytes_hint=best_icon_img,
    )


def _encryption_rank(status: str) -> int:
    # Higher rank wins when deduplicating same module in a directory
    return {
        "plaintext": 4,
        "decrypted": 3,
        "no_abc": 2,
        "encrypted_codeprotect": 1,
        "encrypted_unknown": 0,
    }.get(status, 0)


def _topo_sort_modules(modules: Dict[str, HapModuleInfo], bundle_name: str) -> Tuple[List[str], List[Dict[str, str]]]:
    """Topological load order: dependencies first, entry module last."""
    missing: List[Dict[str, str]] = []
    visited: Dict[str, int] = {}  # 0=unvisited, 1=visiting, 2=done
    order: List[str] = []

    def dfs(name: str) -> None:
        state = visited.get(name, 0)
        if state == 2 or state == 1:
            return
        visited[name] = 1
        mod = modules[name]
        for dep in mod.dependencies:
            if dep.bundle_name and dep.bundle_name != bundle_name:
                missing.append({
                    "requiredBy": name,
                    "bundleName": dep.bundle_name,
                    "moduleName": dep.module_name,
                    "kind": "external_hsp",
                })
            elif dep.module_name in modules:
                dfs(dep.module_name)
            elif dep.module_name:
                missing.append({
                    "requiredBy": name,
                    "bundleName": dep.bundle_name or bundle_name,
                    "moduleName": dep.module_name,
                    "kind": "missing_local_hsp",
                })
        visited[name] = 2
        order.append(name)

    # Process shared modules first, then feature, then entry for deterministic order
    type_prio = {"shared": 0, "feature": 1, "entry": 2}
    for mname in sorted(modules.keys(), key=lambda k: (type_prio.get(modules[k].module_type, 1), k)):
        dfs(mname)
    return order, missing


def parse_bundle(target: str | Path, verify_checksum: bool = True) -> AppBundle:
    """Parse a single .hap/.hsp, a .app archive, a directory of .hap/.hsp files,
    or an unpacked module directory containing module.json."""
    p = Path(target).expanduser().resolve()
    if not p.exists():
        raise FileNotFoundError(f"Target not found: {p}")

    raw_modules: List[HapModuleInfo] = []

    if p.is_dir():
        if (p / "module.json").is_file():
            raw_modules.append(_parse_unpacked_module_dir(p, verify_checksum=verify_checksum))
        else:
            candidates = sorted(
                f for f in p.iterdir()
                if f.is_file() and f.suffix.lower() in (".hap", ".hsp", ".app")
            )
            if not candidates:
                # Check one level deeper for unpacked module subdirs
                subdirs = sorted(d for d in p.iterdir() if d.is_dir() and (d / "module.json").is_file())
                for d in subdirs:
                    raw_modules.append(_parse_unpacked_module_dir(d, verify_checksum=verify_checksum))
            for cand in candidates:
                if cand.suffix.lower() == ".app":
                    raw_modules.extend(_parse_app_archive(cand, verify_checksum=verify_checksum))
                else:
                    with zipfile.ZipFile(cand, "r") as zf:
                        kind = "hsp" if cand.suffix.lower() == ".hsp" else "hap"
                        raw_modules.append(
                            _parse_single_module_from_zip(
                                zf, str(cand), kind, cand.stat().st_size, verify_checksum=verify_checksum
                            )
                        )
    else:
        ext = p.suffix.lower()
        if ext == ".app":
            raw_modules.extend(_parse_app_archive(p, verify_checksum=verify_checksum))
        else:
            with zipfile.ZipFile(p, "r") as zf:
                if "module.json" in zf.namelist():
                    kind = "hsp" if ext == ".hsp" else "hap"
                    raw_modules.append(
                        _parse_single_module_from_zip(
                            zf, str(p), kind, p.stat().st_size, verify_checksum=verify_checksum
                        )
                    )
                else:
                    # Might be a .app renamed or multi-hap zip
                    nested = [n for n in zf.namelist() if n.lower().endswith((".hap", ".hsp"))]
                    if not nested:
                        raise ValueError(f"Archive contains neither module.json nor nested .hap/.hsp: {p}")
                    raw_modules.extend(_parse_app_archive(p, verify_checksum=verify_checksum))

    if not raw_modules:
        raise ValueError(f"No valid HAP/HSP modules found in: {p}")

    # Deduplicate modules with the same module_name, preferring plaintext/decrypted over encrypted.
    modules: Dict[str, HapModuleInfo] = {}
    skipped: List[Dict[str, str]] = []
    for m in raw_modules:
        key = m.module_name or Path(m.source_path).stem
        if key not in modules:
            modules[key] = m
        else:
            prev = modules[key]
            new_r = _encryption_rank(m.encryption.status)
            old_r = _encryption_rank(prev.encryption.status)
            prefer_new = new_r > old_r or (new_r == old_r and "decrypted" in Path(m.source_path).name.lower())
            if prefer_new:
                skipped.append({
                    "module": key,
                    "skipped": prev.source_path,
                    "skippedStatus": prev.encryption.status,
                    "kept": m.source_path,
                    "keptStatus": m.encryption.status,
                })
                modules[key] = m
            else:
                skipped.append({
                    "module": key,
                    "skipped": m.source_path,
                    "skippedStatus": m.encryption.status,
                    "kept": prev.source_path,
                    "keptStatus": prev.encryption.status,
                })

    # Choose entry module
    entry_mod: Optional[HapModuleInfo] = None
    for m in modules.values():
        if m.module_type == "entry":
            entry_mod = m
            break
    if entry_mod is None:
        entry_mod = next(iter(modules.values()))

    bundle_name = entry_mod.bundle_name
    app_label = entry_mod.app_label or bundle_name
    load_order, missing_deps = _topo_sort_modules(modules, bundle_name)

    main_ability = entry_mod.main_element or (entry_mod.abilities[0].name if entry_mod.abilities else None)
    enc_summary = {name: mod.encryption.status for name, mod in modules.items()}
    all_plain = all(
        mod.encryption.status in ("plaintext", "decrypted", "no_abc")
        for mod in modules.values()
    )
    total_so = sum(len(m.native_libs) for m in modules.values())
    all_fw = sorted({fw for m in modules.values() for fw in m.frameworks_detected})

    return AppBundle(
        input_path=str(p),
        bundle_name=bundle_name,
        app_label=app_label,
        version_name=entry_mod.version_name,
        version_code=entry_mod.version_code,
        entry_module=entry_mod.module_name,
        main_ability=main_ability,
        modules=modules,
        load_order=load_order,
        missing_dependencies=missing_deps,
        skipped_duplicates=skipped,
        total_so_count=total_so,
        all_plaintext=all_plain,
        encryption_summary=enc_summary,
        frameworks_detected=all_fw,
    )


def _parse_app_archive(app_path: Path, verify_checksum: bool = True) -> List[HapModuleInfo]:
    import io

    out: List[HapModuleInfo] = []
    with zipfile.ZipFile(app_path, "r") as outer:
        for name in sorted(outer.namelist()):
            if name.lower().endswith((".hap", ".hsp")):
                raw = outer.read(name)
                with zipfile.ZipFile(io.BytesIO(raw), "r") as inner:
                    if "module.json" in inner.namelist():
                        out.append(
                            _parse_single_module_from_zip(
                                inner,
                                source_path=str(app_path),
                                source_kind="app_member",
                                file_size=len(raw),
                                verify_checksum=verify_checksum,
                                member_in_app=name,
                            )
                        )
    return out


def extract_icon_bytes(bundle: AppBundle) -> Optional[Tuple[str, bytes]]:
    """Extract the best available app icon raster bytes (filename, bytes)."""
    entry = bundle.get_entry()
    if not entry or not entry.icon_bytes_hint:
        return None
    inner = entry.icon_bytes_hint
    try:
        if entry.source_kind == "unpacked_dir":
            p = Path(entry.source_path) / inner
            if p.is_file():
                return (p.name, p.read_bytes())
        elif entry.source_kind == "app_member":
            import io
            with zipfile.ZipFile(entry.source_path, "r") as outer:
                with zipfile.ZipFile(io.BytesIO(outer.read(entry.member_in_app)), "r") as zf:
                    if inner in zf.namelist():
                        return (Path(inner).name, zf.read(inner))
        else:
            with zipfile.ZipFile(entry.source_path, "r") as zf:
                if inner in zf.namelist():
                    return (Path(inner).name, zf.read(inner))
    except Exception:
        return None
    return None


def extract_bundle(bundle: AppBundle, out_dir: str | Path, overwrite: bool = False) -> Path:
    """Unpack all modules in topological order to out_dir/<module_name>/ and write manifest."""
    import io

    dst = Path(out_dir).expanduser().resolve()
    if dst.exists() and overwrite:
        shutil.rmtree(dst)
    dst.mkdir(parents=True, exist_ok=True)

    for mod_name in bundle.load_order:
        mod = bundle.modules[mod_name]
        mod_dir = dst / mod_name
        if mod_dir.exists() and (mod_dir / "module.json").is_file() and not overwrite:
            continue
        mod_dir.mkdir(parents=True, exist_ok=True)
        if mod.source_kind == "unpacked_dir":
            shutil.copytree(mod.source_path, mod_dir, dirs_exist_ok=True)
        elif mod.source_kind == "app_member":
            with zipfile.ZipFile(mod.source_path, "r") as outer:
                with zipfile.ZipFile(io.BytesIO(outer.read(mod.member_in_app)), "r") as zf:
                    _safe_extract_zip(zf, mod_dir)
        else:
            with zipfile.ZipFile(mod.source_path, "r") as zf:
                _safe_extract_zip(zf, mod_dir)

    manifest_path = dst / "hapsim-bundle.json"
    manifest_path.write_text(json.dumps(bundle.to_dict(), indent=2, ensure_ascii=False), "utf-8")
    return dst


def _safe_extract_zip(zf: zipfile.ZipFile, dest_dir: Path) -> None:
    base = dest_dir.resolve()
    for member in zf.infolist():
        target = (base / member.filename).resolve()
        if not str(target).startswith(str(base) + os.sep) and target != base:
            continue
        if member.is_dir():
            target.mkdir(parents=True, exist_ok=True)
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            with zf.open(member, "r") as src, open(target, "wb") as dst:
                shutil.copyfileobj(src, dst)


def format_inspect_summary(bundle: AppBundle) -> str:
    lines: List[str] = []
    lines.append(f"Bundle:      {bundle.bundle_name}")
    lines.append(f"App Label:   {bundle.app_label}")
    lines.append(f"Version:     {bundle.version_name} (code {bundle.version_code})")
    lines.append(f"Entry:       {bundle.entry_module} / {bundle.main_ability or '(none)'}")
    lines.append(f"Frameworks:  {', '.join(bundle.frameworks_detected) or 'Unknown'}")
    lines.append(f"Plaintext:   {'YES (runnable)' if bundle.all_plaintext else 'NO (contains encrypted modules)'}")
    lines.append(f"Modules ({len(bundle.modules)}), load order: {' -> '.join(bundle.load_order)}")

    for mname in bundle.load_order:
        m = bundle.modules[mname]
        enc = m.encryption
        sz_mb = m.file_size / (1024 * 1024)
        lines.append(
            f"  - [{m.module_type:7s}] {m.module_name} ({sz_mb:.1f} MB) | "
            f"abc={enc.status} ({enc.abc_num_classes} cls) | "
            f".so={len(m.native_libs)} | res={m.resource_count}"
        )
        if m.abilities:
            ab_str = ", ".join(f"{a.name}{'*' if a.is_main else ''}" for a in m.abilities[:8])
            if len(m.abilities) > 8:
                ab_str += f" (+{len(m.abilities) - 8} more)"
            lines.append(f"      abilities: {ab_str}")
        if m.dependencies:
            dep_str = ", ".join(f"{d.module_name}" for d in m.dependencies)
            lines.append(f"      depends:   {dep_str}")
        if m.native_libs:
            sample = ", ".join(l.name for l in m.native_libs[:6])
            if len(m.native_libs) > 6:
                sample += f" (+{len(m.native_libs) - 6} more)"
            lines.append(f"      libs:      {sample}")
            if len(m.native_lib_dirs) > 1:
                lines.append(f"      lib_dirs:  {', '.join(m.native_lib_dirs)}")
        if enc.status not in ("plaintext", "decrypted", "no_abc"):
            lines.append(f"      WARNING:   {enc.detail}")

    if bundle.missing_dependencies:
        lines.append(f"Missing Dependencies ({len(bundle.missing_dependencies)}):")
        for md in bundle.missing_dependencies:
            lines.append(f"  ! {md['requiredBy']} -> {md['bundleName']}:{md['moduleName']} ({md['kind']})")

    if bundle.skipped_duplicates:
        lines.append(f"Deduplicated Modules ({len(bundle.skipped_duplicates)}):")
        for sk in bundle.skipped_duplicates:
            lines.append(
                f"  * {sk['module']}: kept {os.path.basename(sk['kept'])} ({sk['keptStatus']}), "
                f"skipped {os.path.basename(sk['skipped'])} ({sk['skippedStatus']})"
            )

    return "\n".join(lines)


def main(argv: Optional[List[str]] = None) -> int:
    import argparse

    ap = argparse.ArgumentParser(prog="hapsim inspect", description="Inspect HarmonyOS HAP/HSP/.app packages")
    ap.add_argument("target", help="Path to .hap, .hsp, .app, or directory of packages")
    ap.add_argument("--json", action="store_true", dest="as_json", help="Emit full machine-readable JSON")
    ap.add_argument("--no-verify-checksum", action="store_true", help="Skip full PANDA adler32 checksum check")
    ap.add_argument("--verify-checksum", action="store_true", help="(Default) Verify full PANDA adler32 checksum")
    ap.add_argument("--extract", metavar="DIR", help="Also extract modules to DIR")
    args = ap.parse_args(argv)

    bundle = parse_bundle(args.target, verify_checksum=not args.no_verify_checksum)
    if args.extract:
        extract_bundle(bundle, args.extract)
    if args.as_json:
        print(json.dumps(bundle.to_dict(), indent=2, ensure_ascii=False))
    else:
        print(format_inspect_summary(bundle))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
