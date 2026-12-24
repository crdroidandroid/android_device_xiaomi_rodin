#!/usr/bin/env python3
"""Generate XiaomiParts Android resources for every rodin product language.

Usage:
  generate_translations.py [locale...]   regenerate whole catalogs (overwrites them)
  generate_translations.py --missing [locale...]
                                         translate only strings a catalog lacks
  generate_translations.py --untranslated [locale...]
                                         retry strings that are still identical to English
  generate_translations.py --validate    check every catalog against values/strings.xml
"""

from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
import re
import sys
import time
import xml.etree.ElementTree as ET

from googletrans import SyncTranslator


ROOT = Path(__file__).resolve().parents[1]
ANDROID_ROOT = ROOT.parents[3]
SOURCE = ROOT / "res" / "values" / "strings.xml"
PLACEHOLDER_RE = re.compile(r"%(\d+)\$([a-zA-Z])")

MISSING_BATCH_PAUSE = 1.0
MISSING_LOCALE_PAUSE = 2.0
RETRY_PAUSE = 0.5
RATE_LIMIT_WAIT = 30.0
RATE_LIMIT_RETRIES = 3

_TRANSLATOR = SyncTranslator(raise_exception=True)


# Resource qualifier, translation-service language code.
LOCALES = [
    ("af", "af"), ("am", "am"), ("ar", "ar"), ("as", "as"),
    ("az", "az"), ("be", "be"), ("bg", "bg"), ("bn", "bn"),
    ("bs", "bs"), ("ca", "ca"), ("cs", "cs"), ("da", "da"),
    ("de", "de"), ("el", "el"), ("es", "es"), ("et", "et"),
    ("eu", "eu"), ("fa", "fa"), ("fi", "fi"), ("fr", "fr"),
    ("gl", "gl"), ("gu", "gu"), ("hi", "hi"), ("hr", "hr"),
    ("hu", "hu"), ("hy", "hy"), ("in", "id"), ("is", "is"),
    ("iw", "he"), ("ja", "ja"), ("ka", "ka"), ("kk", "kk"),
    ("km", "km"), ("kn", "kn"), ("ko", "ko"), ("ky", "ky"),
    ("lo", "lo"), ("lt", "lt"), ("lv", "lv"), ("mk", "mk"),
    ("ml", "ml"), ("mn", "mn"), ("mr", "mr"), ("ms", "ms"),
    ("my", "my"), ("nb", "no"), ("ne", "ne"), ("nl", "nl"),
    ("or", "or"), ("pa", "pa"), ("pl", "pl"),
    ("pt-rBR", "pt"), ("pt-rPT", "pt"), ("ro", "ro"),
    ("ru", "ru"), ("si", "si"), ("sk", "sk"), ("sl", "sl"),
    ("sq", "sq"), ("sr", "sr"), ("b+sr+Latn", "sr-Latn"),
    ("sv", "sv"), ("sw", "sw"), ("ta", "ta"), ("te", "te"),
    ("th", "th"), ("tl", "tl"), ("tr", "tr"), ("uk", "uk"),
    ("ur", "ur"), ("uz", "uz"), ("vi", "vi"),
    ("zh-rCN", "zh-CN"), ("zh-rHK", "zh-TW"), ("zh-rTW", "zh-TW"),
    ("zu", "zu"), ("ast-rES", "es"), ("ckb", "ckb"),
    ("gd", "gd"), ("cy", "cy"), ("fur-rIT", "fur"),
    ("nn-rNO", "no"),
]


def source_strings() -> list[tuple[str, str]]:
    root = ET.parse(SOURCE).getroot()
    return [
        (node.attrib["name"], "".join(node.itertext()))
        for node in root.findall("string")
    ]


def protect_placeholders(text: str) -> str:
    return PLACEHOLDER_RE.sub(lambda match: f"__ARG{match.group(1)}{match.group(2)}__", text)


def restore_placeholders(text: str) -> str:
    return re.sub(r"__ARG(\d+)([a-zA-Z])__", r"%\1$\2", text)


def normalize_placeholders(text: str, source: str) -> str:
    expected = PLACEHOLDER_RE.findall(source)
    normalized = text
    for number, kind in expected:
        normalized = re.sub(
            rf"__ARG{number}(?:{kind})?_*",
            f"%{number}${kind}",
            normalized,
            flags=re.IGNORECASE,
        )
        cyrillic_kind = {"s": "с", "d": "д"}.get(kind.lower(), kind)
        normalized = re.sub(
            rf"__АРГ{number}(?:{cyrillic_kind})?_*",
            f"%{number}${kind}",
            normalized,
            flags=re.IGNORECASE,
        )
    if sorted(PLACEHOLDER_RE.findall(normalized)) != sorted(expected):
        raise RuntimeError(
            f"placeholder mismatch: source={source!r}, translation={normalized!r}",
        )
    return normalized


def is_retryable(error: Exception) -> bool:
    message = str(error)
    return "429" in message or "500" in message


def translate_one(language: str, text: str) -> str:
    protected = protect_placeholders(text)
    for attempt in range(RATE_LIMIT_RETRIES + 1):
        try:
            result = _TRANSLATOR.translate(protected, src="en", dest=language)
            return restore_placeholders(result.text.strip())
        except Exception as error:
            if is_retryable(error) and attempt < RATE_LIMIT_RETRIES:
                wait = RATE_LIMIT_WAIT * (attempt + 1)
                code = "429" if "429" in str(error) else "500"
                print(f"{code} em {language}, aguardando {wait:.0f}s...", flush=True)
                time.sleep(wait)
            else:
                raise
    raise RuntimeError(f"tradução falhou para {language}")


def translate_many(language: str, texts: list[str]) -> list[str]:
    protected = [protect_placeholders(t) for t in texts]
    for attempt in range(RATE_LIMIT_RETRIES + 1):
        try:
            results = _TRANSLATOR.translate(protected, src="en", dest=language)
            return [restore_placeholders(r.text.strip()) for r in results]
        except Exception as error:
            if is_retryable(error) and attempt < RATE_LIMIT_RETRIES:
                wait = RATE_LIMIT_WAIT * (attempt + 1)
                code = "429" if "429" in str(error) else "500"
                print(f"{code} em {language}, aguardando {wait:.0f}s...", flush=True)
                time.sleep(wait)
            else:
                raise
    raise RuntimeError(f"tradução em lote falhou para {language}")


def xml_escape(value: str) -> str:
    return (
        value.replace("&", "&amp;")
        .replace("<", "&lt;")
        .replace(">", "&gt;")
        .replace('"', "&quot;")
        .replace("'", "\\'")
    )


OFFICIAL_SETTINGS_STRINGS = {
    "cancel": "cancel",
    "dismiss": "dismiss",
    "cpu_apply": "apply",
    "screen_resolution_dialog_confirm": "apply",
    "screen_resolution_dialog_cancel": "cancel",
    "thermal_apply": "apply",
    "thermal_reset_confirm": "reset",
    "cpu_profile_economy": "battery_saver",
}


def official_settings_string(qualifier: str, name: str) -> str | None:
    resource_name = OFFICIAL_SETTINGS_STRINGS.get(name)
    if not resource_name:
        return None
    candidates = [
        ANDROID_ROOT / "packages/apps/Settings/res" / f"values-{qualifier}" / "strings.xml",
        ANDROID_ROOT / "vendor/crowdin/overlay/packages/apps/Settings/res" /
            f"values-{qualifier}" / "strings.xml",
    ]
    for candidate in candidates:
        if not candidate.exists():
            continue
        node = ET.parse(candidate).getroot().find(f"string[@name='{resource_name}']")
        if node is None:
            continue
        value = "".join(node.itertext()).strip()
        if len(value) >= 2 and value[0] == value[-1] == '"':
            value = value[1:-1]
        return value
    return None


def translate_locale(
    qualifier: str,
    language: str,
    entries: list[tuple[str, str]],
    single: bool = False,
) -> str:
    if single:
        translated = {index: translate_one(language, value)
                      for index, (_, value) in enumerate(entries)}
    else:
        translated = {index: value
                      for index, value in enumerate(translate_many(
                          language, [v for _, v in entries]))}

    output_dir = ROOT / "res" / f"values-{qualifier}"
    output_dir.mkdir(parents=True, exist_ok=True)
    output = output_dir / "strings.xml"
    lines = [
        '<?xml version="1.0" encoding="utf-8"?>',
        "<!-- Machine-translated baseline with official AOSP terminology where available. -->",
        "<resources>",
    ]
    for index, (name, source) in enumerate(entries):
        value = official_settings_string(qualifier, name) or translated[index]
        value = normalize_placeholders(value, source)
        lines.append(f'    <string name="{name}">{xml_escape(value)}</string>')
    lines.extend(["</resources>", ""])
    output.write_text("\n".join(lines), encoding="utf-8")
    old_output = output_dir / "cpu_strings.xml"
    if old_output.exists():
        old_output.unlink()
    return qualifier


STRING_LINE_RE = re.compile(r'^\s*<string name="([^"]+)"[^>]*>.*</string>\s*$')


def fill_missing_locale(
    qualifier: str,
    language: str,
    entries: list[tuple[str, str]],
) -> str | None:
    output = ROOT / "res" / f"values-{qualifier}" / "strings.xml"
    if not output.exists():
        return None
    lines = output.read_text(encoding="utf-8").splitlines()
    existing: dict[str, str] = {}
    for line in lines:
        match = STRING_LINE_RE.match(line)
        if match:
            existing[match.group(1)] = line
    source_names = {name for name, _ in entries}
    extra = existing.keys() - source_names
    if extra:
        print(f"WARN {qualifier}: ignorando {len(extra)} strings extras: {sorted(extra)}", flush=True)
    missing = [(name, value) for name, value in entries if name not in existing]
    if not missing:
        return None

    translated_list = translate_many(language, [v for _, v in missing])
    translated = {index: value for index, value in enumerate(translated_list)}

    new_lines: dict[str, str] = {}
    for index, (name, source) in enumerate(missing):
        value = official_settings_string(qualifier, name) or translated[index]
        value = normalize_placeholders(value, source)
        new_lines[name] = f'    <string name="{name}">{xml_escape(value)}</string>'

    result = list(lines)
    position = {
        name: i
        for i, line in enumerate(result)
        if (m := STRING_LINE_RE.match(line)) and (name := m.group(1))
    }
    first_string = min(position.values())
    anchor_line = first_string - 1
    for name, _ in entries:
        if name in position:
            anchor_line = position[name]
            continue
        anchor_line += 1
        result.insert(anchor_line, new_lines[name])
        position = {k: (v + 1 if v >= anchor_line else v) for k, v in position.items()}
        position[name] = anchor_line
    output.write_text("\n".join(result) + "\n", encoding="utf-8")
    return f"{qualifier} (+{len(missing)})"


def retry_untranslated(entries: list[tuple[str, str]], requested: set[str]) -> None:
    """Translate again, one by one, the strings that are still identical to English."""
    for qualifier, language in LOCALES:
        output = ROOT / "res" / f"values-{qualifier}" / "strings.xml"
        if (requested and qualifier not in requested) or not output.exists():
            continue
        lines = output.read_text(encoding="utf-8").splitlines()
        sources = dict(entries)
        changed = remaining = 0
        for i, line in enumerate(lines):
            match = STRING_LINE_RE.match(line)
            if not match or match.group(1) not in sources:
                continue
            name = match.group(1)
            source = sources[name]
            value = "".join(ET.fromstring(line.strip()).itertext()).replace("\\", "")
            # Se a tradução for idêntica ao original, provavelmente não foi traduzida
            if value == source.replace("\\", ""):
                pass  # continua para tentar traduzir
            else:
                continue  # já foi traduzida, pula
            # Se não houver palavras traduzíveis (só números, símbolos, unidades), pula
            if not re.search(r"[A-Za-z]{2,}", PLACEHOLDER_RE.sub("", source)):
                continue
            try:
                new = normalize_placeholders(translate_one(language, source), source)
            except Exception as error:
                print(f"FAILED {qualifier} {name}: {error}", flush=True)
                remaining += 1
                continue
            if new == source:
                remaining += 1
            else:
                lines[i] = f'    <string name="{name}">{xml_escape(new)}</string>'
                changed += 1
            time.sleep(RETRY_PAUSE)
        if changed:
            output.write_text("\n".join(lines) + "\n", encoding="utf-8")
        if changed or remaining:
            print(f"{qualifier}: {changed} translated, {remaining} still in English", flush=True)


def validate_catalogs() -> None:
    entries = source_strings()
    source = dict(entries)
    failures: list[str] = []
    catalogs = sorted((ROOT / "res").glob("values-*/strings.xml"))
    for catalog in catalogs:
        nodes = ET.parse(catalog).getroot().findall("string")
        translated = {
            node.attrib["name"]: "".join(node.itertext())
            for node in nodes
        }
        missing = source.keys() - translated.keys()
        extra = translated.keys() - source.keys()
        placeholders = [
            name
            for name in source.keys() & translated.keys()
            if sorted(PLACEHOLDER_RE.findall(source[name])) !=
                sorted(PLACEHOLDER_RE.findall(translated[name]))
        ]
        if len(nodes) != len(entries) or missing or extra or placeholders:
            failures.append(
                f"{catalog.parent.name}: count={len(nodes)}, "
                f"missing={sorted(missing)}, extra={sorted(extra)}, "
                f"placeholders={placeholders}",
            )
    if failures:
        raise SystemExit("\n".join(failures))
    print(
        f"{len(catalogs)} localized catalogs validated; "
        f"{len(entries)} strings per catalog",
    )


def fill_missing(entries: list[tuple[str, str]], requested: set[str]) -> None:
    locales = [
        (qualifier, language)
        for qualifier, language in LOCALES
        if not requested or qualifier in requested
    ]
    failures: list[str] = []
    for position, (qualifier, language) in enumerate(locales):
        try:
            result = fill_missing_locale(qualifier, language, entries)
        except Exception as error:
            failures.append(f"{qualifier}: {error}")
            print(f"FAILED {qualifier}: {error}", flush=True)
            continue
        if result:
            print(f"filled {result}", flush=True)
            if position < len(locales) - 1:
                time.sleep(MISSING_LOCALE_PAUSE)
    if failures:
        raise SystemExit("\n".join(failures))


def main() -> None:
    if sys.argv[1:] == ["--validate"]:
        validate_catalogs()
        return
    entries = source_strings()
    if sys.argv[1:2] == ["--missing"]:
        fill_missing(entries, set(sys.argv[2:]))
        return
    if sys.argv[1:2] == ["--untranslated"]:
        retry_untranslated(entries, set(sys.argv[2:]))
        return
    requested = set(sys.argv[1:])
    locales = [
        (qualifier, language)
        for qualifier, language in LOCALES
        if qualifier != "it" and (not requested or qualifier in requested)
    ]
    failures: list[str] = []
    with ThreadPoolExecutor(max_workers=4) as executor:
        futures = {
            executor.submit(
                translate_locale,
                qualifier,
                language,
                entries,
                bool(requested),
            ): qualifier
            for qualifier, language in locales
        }
        for future in as_completed(futures):
            qualifier = futures[future]
            try:
                print(f"translated {future.result()}", flush=True)
            except Exception as error:
                failures.append(f"{qualifier}: {error}")
                print(f"FAILED {qualifier}: {error}", flush=True)
    if failures:
        raise SystemExit("\n".join(failures))


if __name__ == "__main__":
    main()