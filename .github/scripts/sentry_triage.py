#!/usr/bin/env python3
"""Automated Sentry crash triage for iTwin/imodel-native.

Fetches unresolved crashes from Sentry, filters out non-imodel-native false
positives (e.g. Electron OOM, V8, external native addons), enriches actionable
crashes with source snippets, git history, CODEOWNERS, and an optional GitHub
Models root-cause summary, and files deduplicated GitHub issues.
"""

from __future__ import annotations

import argparse
import dataclasses
import fnmatch
import json
import os
import re
import subprocess
import sys
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any

DEFAULT_SENTRY_ORG = "bentley-systems-inc"
DEFAULT_SENTRY_PROJECT = "imodeljsnodeaddon"
DEFAULT_SENTRY_HOST = "https://bentley-systems-inc.sentry.io"
DEFAULT_AI_ENDPOINT = "https://models.github.ai/inference/chat/completions"
DEFAULT_AI_MODEL = "gpt-6-luna"
ISSUE_MARKER_PREFIX = "sentry-issue-id:"

# External / non-imodel-native modules that commonly report to the same Electron Crashpad project.
EXTERNAL_ADDON_MODULES = {
    "ccapi.dll",
    "connectionclient-ts.node",
    "napiforwarder.dll",
    "pweintegration.dll",
    "studio-win32-utils.node",
}

EXTERNAL_PATH_MARKERS = (
    "@bentley/connectionclient-ts",
    "@bentley\\connectionclient-ts",
    "pweintegration",
    "studio-win32-utils",
)

OOM_FUNCTION_PATTERNS = (
    re.compile(r"partition_alloc::.*(?:OnNoMemory|TerminateBecauseOutOfMemory)", re.I),
    re.compile(r"v8::internal::V8::FatalProcessOutOfMemory", re.I),
    re.compile(r"FatalProcessOutOfMemory", re.I),
    re.compile(r"\b(?:std::)?bad_alloc\b", re.I),
    re.compile(r"BeAllocator.*OutOfMemory|OutOfMemoryHandler", re.I),
)

OOM_EXCEPTION_PATTERNS = (
    re.compile(r"\b(?:out[_ ]?of[_ ]?memory|oom|bad_alloc|STATUS_NO_MEMORY)\b", re.I),
    re.compile(r"0x(?:e0000008|c0000017)", re.I),  # Chromium Windows OOM / STATUS_NO_MEMORY
)

K8S_OR_HOST_KILL_SIGNALS = {
    "SIGKILL",
    "SIGTERM",
    "SIGINT",
    "SIGHUP",
    "SIGQUIT",
}

ELECTRON_HOST_MODULES = {
    "itwinstudio.exe",
    "electron framework",
    "electron.exe",
    "node.exe",
}

IMODEL_NATIVE_MODULE_PATTERNS = (
    re.compile(r"^(?:lib)?iTwin.+\.(?:dll|so|dylib)(?:\.\d+)*$", re.I),
    re.compile(r"^imodeljs-.*\.node$", re.I),
    re.compile(r"^iModelJsNodeAddon.*\.(?:node|dll|so|dylib)$", re.I),
    re.compile(r"^(?:lib)?Be(?:SQLite|Dgn|EC|Geom|Units|Bentley).*\.(?:dll|so|dylib)(?:\.\d+)*$", re.I),
)

IMODEL_NATIVE_SYMBOL_PATTERNS = (
    re.compile(r"^`?BentleyM\d+::"),
    re.compile(r"^`?Bentley::"),
    re.compile(r"^`?IModelJsNative::"),
    re.compile(r"^`?BeFolly::"),
)

REPO_PATH_RE = re.compile(
    r"(?:^|[\\/])imodel-native[\\/]((?:iModelCore|iModelJsNodeAddon)[\\/].+)$",
    re.I,
)


@dataclasses.dataclass
class FrameInfo:
    index: int
    package_path: str
    package_name: str
    function: str
    filename: str
    line_no: int | None
    abs_path: str
    repo_path: str | None
    is_imodel_native: bool
    source_snippet: str = ""
    blame_line: str = ""
    recent_commits: list[str] = dataclasses.field(default_factory=list)


@dataclasses.dataclass
class TriageResult:
    issue_id: str
    title: str
    permalink: str
    count: int
    user_count: int
    first_seen: str
    last_seen: str
    actionable: bool
    category: str
    reason: str
    exception_type: str
    exception_value: str
    tags: dict[str, str]
    product_info: str
    frames: list[FrameInfo]
    native_frames: list[FrameInfo]
    owners: list[str]
    ai_summary: str = ""


def load_sentry_token() -> str:
    token = os.environ.get("SENTRY_AUTH_TOKEN", "").strip()
    if token:
        return token
    rc = Path.home() / ".sentryclirc"
    if rc.is_file():
        m = re.search(r"^\s*token\s*=\s*(\S+)", rc.read_text(encoding="utf-8"), re.M)
        if m:
            return m.group(1).strip()
    raise RuntimeError(
        "Sentry auth token not found. Set SENTRY_AUTH_TOKEN or configure ~/.sentryclirc."
    )


def http_json(
    url: str,
    headers: dict[str, str],
    payload: dict[str, Any] | None = None,
    timeout: int = 30,
) -> Any:
    data = json.dumps(payload).encode("utf-8") if payload is not None else None
    req = urllib.request.Request(url, data=data, headers=headers)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def normalize_repo_path(abs_path: str | None) -> str | None:
    if not abs_path:
        return None
    m = REPO_PATH_RE.search(abs_path)
    if not m:
        return None
    return m.group(1).replace("\\", "/")


def basename_any_os(path: str | None) -> str:
    if not path:
        return ""
    return path.replace("\\", "/").rsplit("/", 1)[-1]


def is_external_frame(package_path: str, package_name: str) -> bool:
    low_path = package_path.lower()
    low_name = package_name.lower()
    if low_name in EXTERNAL_ADDON_MODULES:
        return True
    return any(marker in low_path for marker in EXTERNAL_PATH_MARKERS)


def is_imodel_native_frame(
    package_path: str,
    package_name: str,
    function: str,
    repo_path: str | None,
) -> bool:
    if is_external_frame(package_path, package_name):
        return False
    if repo_path:
        return True
    if any(p.match(package_name) for p in IMODEL_NATIVE_MODULE_PATTERNS):
        return True
    if function and any(p.match(function) for p in IMODEL_NATIVE_SYMBOL_PATTERNS):
        return True
    return False


def extract_exception_frames(event: dict[str, Any]) -> tuple[str, str, str, list[FrameInfo]]:
    exc_type = ""
    exc_value = ""
    signal_name = ""
    raw_frames: list[dict[str, Any]] = []

    for entry in event.get("entries", []):
        if entry.get("type") == "exception":
            values = entry.get("data", {}).get("values", [])
            if values:
                exc = values[-1]
                exc_type = exc.get("type") or ""
                exc_value = exc.get("value") or ""
                mech_meta = (exc.get("mechanism") or {}).get("meta") or {}
                signal_name = str((mech_meta.get("signal") or {}).get("name") or "").upper()
                raw_frames = (exc.get("stacktrace") or {}).get("frames") or []
                break

    if not raw_frames:
        for entry in event.get("entries", []):
            if entry.get("type") == "threads":
                for th in entry.get("data", {}).get("values", []):
                    if th.get("crashed"):
                        raw_frames = (th.get("stacktrace") or {}).get("frames") or []
                        break

    frames: list[FrameInfo] = []
    # Sentry stores frames bottom-to-top; reverse so index 0 is top of crashing stack.
    for idx, fr in enumerate(reversed(raw_frames)):
        pkg_path = fr.get("package") or ""
        pkg_name = basename_any_os(pkg_path)
        func = fr.get("function") or fr.get("symbol") or ""
        abs_path = fr.get("absPath") or ""
        repo_path = normalize_repo_path(abs_path)
        native = is_imodel_native_frame(pkg_path, pkg_name, func, repo_path)
        frames.append(
            FrameInfo(
                index=idx,
                package_path=pkg_path,
                package_name=pkg_name,
                function=func,
                filename=fr.get("filename") or "",
                line_no=fr.get("lineNo"),
                abs_path=abs_path,
                repo_path=repo_path,
                is_imodel_native=native,
            )
        )
    return exc_type, exc_value, signal_name, frames


def classify_crash(
    issue: dict[str, Any],
    event: dict[str, Any],
    min_events: int = 5,
    ignore_threshold: bool = False,
) -> TriageResult:
    issue_id = str(issue.get("id", ""))
    title = issue.get("title") or "(untitled)"
    permalink = issue.get("permalink") or f"{DEFAULT_SENTRY_HOST}/issues/{issue_id}/"
    count = int(issue.get("count") or 0)
    user_count = int(issue.get("userCount") or 0)
    first_seen = issue.get("firstSeen") or ""
    last_seen = issue.get("lastSeen") or ""

    tags = {t["key"]: str(t["value"]) for t in event.get("tags", []) if "key" in t}
    cp = (event.get("contexts") or {}).get("crashpad") or {}
    prod_parts = [cp.get("_productName"), cp.get("_version")]
    if cp.get("prod"):
        prod_parts.append(f"({cp.get('prod')} {cp.get('ver', '')})".strip())
    product_info = " ".join(p for p in prod_parts if p)

    exc_type, exc_value, signal_name, frames = extract_exception_frames(event)
    native_frames = [f for f in frames if f.is_imodel_native]

    # 1. Must have imodel-native code on the crashing stack trace first.
    if not native_frames:
        external = [f for f in frames if is_external_frame(f.package_path, f.package_name)]
        if external:
            mods = ", ".join(dict.fromkeys(f.package_name for f in external))
            category = "external-addon"
            reason = f"Crash in external native addon ({mods}); no imodel-native frames."
        elif any(f.package_name.lower() in ELECTRON_HOST_MODULES or "electron" in f.package_name.lower() or "helper" in f.package_name.lower() for f in frames):
            mods = ", ".join(list(dict.fromkeys(f.package_name for f in frames if f.package_name))[:3])
            category = "electron-host"
            reason = f"Electron/Chromium/Node host crash ({mods}); no imodel-native frames."
        else:
            mods = ", ".join(list(dict.fromkeys(f.package_name for f in frames if f.package_name))[:3]) or "unknown"
            category = "system-only"
            reason = f"No imodel-native frames on crashing thread (top modules: {mods})."

        return TriageResult(
            issue_id=issue_id,
            title=title,
            permalink=permalink,
            count=count,
            user_count=user_count,
            first_seen=first_seen,
            last_seen=last_seen,
            actionable=False,
            category=category,
            reason=reason,
            exception_type=exc_type,
            exception_value=exc_value,
            tags=tags,
            product_info=product_info,
            frames=frames,
            native_frames=[],
            owners=[],
        )

    # 2. Reject Kubernetes / container / OS external kills (SIGKILL, SIGTERM, etc.).
    exc_text = f"{exc_type} {exc_value} {signal_name}"
    matched_kill = signal_name if signal_name in K8S_OR_HOST_KILL_SIGNALS else next(
        (sig for sig in K8S_OR_HOST_KILL_SIGNALS if re.search(rf"\b{sig}\b", exc_text, re.I)),
        "",
    )
    if matched_kill:
        return TriageResult(
            issue_id=issue_id,
            title=title,
            permalink=permalink,
            count=count,
            user_count=user_count,
            first_seen=first_seen,
            last_seen=last_seen,
            actionable=False,
            category="k8s-kill",
            reason=f"External process termination signal ({matched_kill}); likely Kubernetes/host kill.",
            exception_type=exc_type,
            exception_value=exc_value,
            tags=tags,
            product_info=product_info,
            frames=frames,
            native_frames=native_frames,
            owners=[],
        )

    # 3. Reject OOM crashes (exception codes/messages or OOM allocator frames).
    if any(p.search(exc_text) for p in OOM_EXCEPTION_PATTERNS):
        return TriageResult(
            issue_id=issue_id,
            title=title,
            permalink=permalink,
            count=count,
            user_count=user_count,
            first_seen=first_seen,
            last_seen=last_seen,
            actionable=False,
            category="oom",
            reason=f"Out-of-memory exception ({exc_type or exc_value}).",
            exception_type=exc_type,
            exception_value=exc_value,
            tags=tags,
            product_info=product_info,
            frames=frames,
            native_frames=native_frames,
            owners=[],
        )
    for f in frames[:10]:
        if any(p.search(f.function) for p in OOM_FUNCTION_PATTERNS):
            return TriageResult(
                issue_id=issue_id,
                title=title,
                permalink=permalink,
                count=count,
                user_count=user_count,
                first_seen=first_seen,
                last_seen=last_seen,
                actionable=False,
                category="oom",
                reason=f"Out-of-memory termination ({f.function}).",
                exception_type=exc_type,
                exception_value=exc_value,
                tags=tags,
                product_info=product_info,
                frames=frames,
                native_frames=native_frames,
                owners=[],
            )

    # 3. Minimum event count gate (skipped for explicit single-issue inspection).
    if not ignore_threshold and count < min_events:
        return TriageResult(
            issue_id=issue_id,
            title=title,
            permalink=permalink,
            count=count,
            user_count=user_count,
            first_seen=first_seen,
            last_seen=last_seen,
            actionable=False,
            category="below-threshold",
            reason=f"imodel-native crash has {count} events (< min_events={min_events}).",
            exception_type=exc_type,
            exception_value=exc_value,
            tags=tags,
            product_info=product_info,
            frames=frames,
            native_frames=native_frames,
            owners=[],
        )

    top_native = native_frames[0]
    return TriageResult(
        issue_id=issue_id,
        title=title,
        permalink=permalink,
        count=count,
        user_count=user_count,
        first_seen=first_seen,
        last_seen=last_seen,
        actionable=True,
        category="imodel-native",
        reason=f"Matched {len(native_frames)} imodel-native frame(s); top: {top_native.package_name}!{top_native.function or '?'}",
        exception_type=exc_type,
        exception_value=exc_value,
        tags=tags,
        product_info=product_info,
        frames=frames,
        native_frames=native_frames,
        owners=[],
    )


def parse_codeowners(codeowners_path: Path) -> list[tuple[str, list[str]]]:
    rules: list[tuple[str, list[str]]] = []
    if not codeowners_path.is_file():
        return rules
    for raw_line in codeowners_path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split()
        if len(parts) >= 2:
            rules.append((parts[0], parts[1:]))
    return rules


def _codeowners_match(pattern: str, rel_path: str) -> bool:
    rel = rel_path.lstrip("/")
    if pattern == "*":
        return True
    anchored = pattern.startswith("/")
    pat = pattern.lstrip("/")
    if pat.endswith("/"):
        if anchored:
            return rel.startswith(pat)
        return rel.startswith(pat) or f"/{pat}" in f"/{rel}"
    if "**" in pat:
        regex = re.escape(pat).replace(r"\*\*/", "(?:.*/)?").replace(r"\*\*", ".*").replace(r"\*", "[^/]*")
        if anchored:
            return re.fullmatch(regex, rel) is not None
        return re.search(f"(?:^|/){regex}$", rel) is not None
    if anchored:
        return fnmatch.fnmatch(rel, pat)
    return fnmatch.fnmatch(rel, pat) or fnmatch.fnmatch(rel.rsplit("/", 1)[-1], pat)


def resolve_owners(repo_paths: list[str], rules: list[tuple[str, list[str]]]) -> list[str]:
    owners: list[str] = []
    for rp in repo_paths:
        matched: list[str] = []
        for pattern, rule_owners in rules:
            if _codeowners_match(pattern, rp):
                matched = rule_owners
        for o in matched:
            if o not in owners:
                owners.append(o)
    return owners


def read_source_snippet(repo_root: Path, repo_path: str, line_no: int | None, context: int = 6) -> str:
    full = repo_root / repo_path
    if not full.is_file() or not line_no or line_no < 1:
        return ""
    try:
        lines = full.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return ""
    start = max(1, line_no - context)
    end = min(len(lines), line_no + context)
    out = []
    for ln in range(start, end + 1):
        marker = ">>>" if ln == line_no else "   "
        out.append(f"{marker} {ln:5d} | {lines[ln - 1]}")
    return "\n".join(out)


def git_enrichment(repo_root: Path, repo_path: str, line_no: int | None) -> tuple[str, list[str]]:
    full = repo_root / repo_path
    if not full.is_file():
        return "", []
    blame_summary = ""
    if line_no and line_no >= 1:
        try:
            proc = subprocess.run(
                ["git", "-C", str(repo_root), "blame", "-L", f"{line_no},{line_no}", "--porcelain", "--", repo_path],
                capture_output=True,
                text=True,
                timeout=10,
                check=False,
            )
            if proc.returncode == 0 and proc.stdout:
                lines = proc.stdout.splitlines()
                sha = lines[0].split()[0][:10]
                author = next((l.split(" ", 1)[1] for l in lines if l.startswith("author ")), "")
                summary = next((l.split(" ", 1)[1] for l in lines if l.startswith("summary ")), "")
                blame_summary = f"`{sha}` ({author}): {summary}"
        except (OSError, subprocess.SubprocessError):
            pass

    recent: list[str] = []
    try:
        proc = subprocess.run(
            ["git", "-C", str(repo_root), "log", "-n", "3", "--format=%h %cs %an: %s", "--", repo_path],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            recent = proc.stdout.strip().splitlines()
    except (OSError, subprocess.SubprocessError):
        pass
    return blame_summary, recent


def enrich_result(result: TriageResult, repo_root: Path, codeowners_rules: list[tuple[str, list[str]]]) -> None:
    seen_paths: list[str] = []
    enriched_count = 0
    for fr in result.native_frames:
        if not fr.repo_path:
            continue
        if fr.repo_path not in seen_paths:
            seen_paths.append(fr.repo_path)
        if enriched_count < 3:
            fr.source_snippet = read_source_snippet(repo_root, fr.repo_path, fr.line_no)
            fr.blame_line, fr.recent_commits = git_enrichment(repo_root, fr.repo_path, fr.line_no)
            if fr.source_snippet:
                enriched_count += 1
    result.owners = resolve_owners(seen_paths[:3], codeowners_rules)


def parse_ai_triage_json(raw_text: str) -> dict[str, Any] | None:
    text = raw_text.strip()
    if text.startswith("```"):
        text = re.sub(r"^```(?:json)?\s*|\s*```$", "", text, flags=re.S).strip()
    try:
        parsed = json.loads(text)
    except json.JSONDecodeError:
        m = re.search(r"\{.*\}", text, re.S)
        if not m:
            return None
        try:
            parsed = json.loads(m.group(0))
        except json.JSONDecodeError:
            return None
    if not isinstance(parsed, dict) or "actionable" not in parsed:
        return None
    return parsed


def ai_triage_crash(result: TriageResult, ai_model: str, ai_endpoint: str) -> None:
    """Use a lightweight LLM to veto non-actionable crashes (OOM, K8s kills, external)
    and generate a concise root-cause note for genuine imodel-native bugs."""
    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN") or ""
    if not token:
        return

    stack_lines = []
    for f in result.frames[:20]:
        loc = f"{f.repo_path or f.filename}:{f.line_no}" if f.line_no else (f.repo_path or f.filename or "?")
        tag = "[imodel-native]" if f.is_imodel_native else ""
        stack_lines.append(f"#{f.index:02d} {tag} [{f.package_name}] {f.function or '?'} ({loc})")

    snippets = []
    for f in result.native_frames:
        if f.source_snippet:
            snippets.append(f"File: {f.repo_path}:{f.line_no}\n{f.source_snippet}")

    prompt = (
        "You are triaging a C++ crash from Sentry for iTwin/imodel-native.\n"
        "Decide whether this is a genuine actionable bug in imodel-native, OR a false positive "
        "to skip (e.g. OOM / memory exhaustion, Kubernetes/container kill such as SIGKILL/SIGTERM/pod eviction, "
        "OS/host shutdown, or a crash caused by an external library where imodel-native is only an innocent bystander).\n\n"
        "Respond with ONLY a valid JSON object matching this schema:\n"
        '{"actionable": true|false, "category": "imodel-native"|"oom"|"k8s-kill"|"external-crash"|"unactionable", '
        '"reason": "one-sentence justification", '
        '"analysis": "concise root-cause hypothesis and next debugging steps (<=160 words; empty if not actionable)"}\n\n'
        f"Exception: {result.exception_type} — {result.exception_value}\n"
        f"Product: {result.product_info}\n"
        f"Tags: {json.dumps(result.tags)}\n\n"
        "Stack trace (top first):\n"
        + "\n".join(stack_lines)
        + "\n\nSource snippets:\n"
        + ("\n\n".join(snippets) if snippets else "(no local source matched)")
    )

    payload = {
        "model": ai_model,
        "messages": [
            {"role": "system", "content": "Return strict JSON only. Be conservative: reject OOMs, Kubernetes/host kills, and non-imodel-native crashes."},
            {"role": "user", "content": prompt},
        ],
        "response_format": {"type": "json_object"},
        "temperature": 0.0,
        "max_tokens": 450,
    }
    headers = {
        "Authorization": f"Bearer {token}",
        "Content-Type": "application/json",
    }
    try:
        resp = http_json(ai_endpoint, headers=headers, payload=payload, timeout=45)
        raw = (resp.get("choices") or [{}])[0].get("message", {}).get("content", "")
        verdict = parse_ai_triage_json(raw)
        if not verdict:
            print(f"::warning::AI triage returned unparseable output for Sentry {result.issue_id}", file=sys.stderr)
            return
        if not bool(verdict.get("actionable")):
            result.actionable = False
            result.category = str(verdict.get("category") or "ai-filtered")
            result.reason = f"LLM filter: {verdict.get('reason') or 'classified as non-actionable'}"
            return
        result.ai_summary = str(verdict.get("analysis") or "").strip()
    except Exception as exc:  # noqa: BLE001 - graceful fallback in CI
        print(f"::warning::AI triage skipped for Sentry {result.issue_id}: {exc}", file=sys.stderr)


def render_issue_title(result: TriageResult) -> str:
    top = result.native_frames[0] if result.native_frames else None
    symbol = (top.function if top and top.function else result.title) or "Native crash"
    if len(symbol) > 80:
        symbol = symbol[:77] + "..."
    return f"[Sentry] Crash in {symbol} (#{result.issue_id})"


def render_issue_body(result: TriageResult) -> str:
    lines = [
        f"<!-- {ISSUE_MARKER_PREFIX} {result.issue_id} -->",
        "",
        "## Sentry Crash Summary",
        f"- **Sentry Issue**: [{result.issue_id}]({result.permalink})",
        f"- **Exception**: `{result.exception_type}` — `{result.exception_value}`",
        f"- **Events / Users**: {result.count} events, {result.user_count} users",
        f"- **First / Last Seen**: {result.first_seen} → {result.last_seen}",
        f"- **Product**: {result.product_info or 'unknown'}",
        f"- **iTwin.js-Core / OS**: `{result.tags.get('iTwin.js-Core', 'unknown')}` / `{result.tags.get('os.name', 'unknown')}`",
    ]
    if result.owners:
        lines.append(f"- **Suggested Owners (`CODEOWNERS`)**: {' '.join(result.owners)}")

    if result.ai_summary:
        lines.extend(["", "## Automated Initial Analysis", result.ai_summary])

    lines.extend(["", "## Crashing Stack Trace (top 20 frames)", "```text"])
    for f in result.frames[:20]:
        loc = f"{f.repo_path or f.filename}:{f.line_no}" if f.line_no else (f.repo_path or f.filename or "?")
        mark = "*" if f.is_imodel_native else " "
        lines.append(f"{mark} #{f.index:02d} [{f.package_name or '?'}] {f.function or '?'} ({loc})")
    lines.append("```")

    enriched = [f for f in result.native_frames if f.source_snippet]
    if enriched:
        lines.extend(["", "## In-Repo Source Context"])
        for f in enriched:
            lines.append(f"### `{f.repo_path}:{f.line_no}` (`{f.function}`)")
            if f.blame_line:
                lines.append(f"- **Blame (crash line)**: {f.blame_line}")
            if f.recent_commits:
                lines.append("- **Recent commits**:")
                for c in f.recent_commits:
                    lines.append(f"  - `{c}`")
            lines.extend(["```cpp", f.source_snippet, "```"])

    lines.extend(["", "---", "_Filed automatically by `sentry-crash-triage.yml`._"])
    return "\n".join(lines)


def find_existing_github_issue(repo: str, sentry_issue_id: str) -> str | None:
    query = f'"{ISSUE_MARKER_PREFIX} {sentry_issue_id}" in:body'
    proc = subprocess.run(
        ["gh", "issue", "list", "--repo", repo, "--state", "all", "--search", query, "--json", "number,url", "--limit", "1"],
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    if proc.returncode != 0:
        print(f"::warning::gh issue list failed for {sentry_issue_id}: {proc.stderr.strip()}", file=sys.stderr)
        return None
    items = json.loads(proc.stdout or "[]")
    return items[0]["url"] if items else None


def create_github_issue(repo: str, title: str, body: str, labels: list[str]) -> str:
    cmd = ["gh", "issue", "create", "--repo", repo, "--title", title, "--body", body]
    for lbl in labels:
        if lbl:
            cmd.extend(["--label", lbl])
    proc = subprocess.run(cmd, capture_output=True, text=True, timeout=30, check=False)
    if proc.returncode != 0 and labels:
        # Retry without labels in case the label does not exist yet in the repo.
        cmd_no_lbl = ["gh", "issue", "create", "--repo", repo, "--title", title, "--body", body]
        proc = subprocess.run(cmd_no_lbl, capture_output=True, text=True, timeout=30, check=False)
    if proc.returncode != 0:
        raise RuntimeError(f"gh issue create failed: {proc.stderr.strip()}")
    return proc.stdout.strip()


def fetch_sentry_issues(
    host: str,
    org: str,
    project: str,
    token: str,
    issue_id: str | None,
    limit: int,
    query: str,
) -> list[tuple[dict[str, Any], dict[str, Any]]]:
    headers = {"Authorization": f"Bearer {token}"}
    if issue_id:
        iss = http_json(f"{host}/api/0/issues/{issue_id}/", headers=headers)
        ev = http_json(f"{host}/api/0/issues/{issue_id}/events/latest/", headers=headers)
        return [(iss, ev)]

    qs = urllib.parse.urlencode({"query": query, "limit": str(limit), "sort": "date"})
    issues = http_json(f"{host}/api/0/projects/{org}/{project}/issues/?{qs}", headers=headers)
    out: list[tuple[dict[str, Any], dict[str, Any]]] = []
    for iss in issues:
        iid = iss["id"]
        ev = http_json(f"{host}/api/0/issues/{iid}/events/latest/", headers=headers)
        out.append((iss, ev))
    return out


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Triage Sentry crashes for imodel-native.")
    parser.add_argument("--sentry-host", default=DEFAULT_SENTRY_HOST)
    parser.add_argument("--sentry-org", default=DEFAULT_SENTRY_ORG)
    parser.add_argument("--sentry-project", default=DEFAULT_SENTRY_PROJECT)
    parser.add_argument("--issue-id", default="", help="Inspect a single Sentry issue ID.")
    parser.add_argument("--query", default="is:unresolved", help="Sentry issue search query.")
    parser.add_argument("--limit", type=int, default=20, help="Max issues to inspect.")
    parser.add_argument("--min-events", type=int, default=5, help="Minimum event count to file.")
    parser.add_argument("--repo-root", default=".", help="Path to imodel-native git checkout.")
    parser.add_argument("--github-repo", default=os.environ.get("GITHUB_REPOSITORY", "iTwin/imodel-native"))
    parser.add_argument("--labels", default="sentry-crash", help="Comma-separated GitHub issue labels.")
    parser.add_argument("--dry-run", action="store_true", help="Analyze and print report without filing issues.")
    parser.add_argument("--enable-ai", action="store_true", help="Enable optional GitHub Models root-cause summary.")
    parser.add_argument("--ai-model", default=os.environ.get("AI_MODEL", DEFAULT_AI_MODEL))
    parser.add_argument("--ai-endpoint", default=os.environ.get("AI_ENDPOINT", DEFAULT_AI_ENDPOINT))
    args = parser.parse_args(argv)

    repo_root = Path(args.repo_root).resolve()
    codeowners_rules = parse_codeowners(repo_root / ".github" / "CODEOWNERS")
    token = load_sentry_token()

    issue_id = args.issue_id.strip() or None
    pairs = fetch_sentry_issues(
        host=args.sentry_host.rstrip("/"),
        org=args.sentry_org,
        project=args.sentry_project,
        token=token,
        issue_id=issue_id,
        limit=args.limit,
        query=args.query,
    )

    labels = [lbl.strip() for lbl in args.labels.split(",") if lbl.strip()]
    summary_rows: list[str] = [
        "## Sentry Crash Triage Report",
        "",
        "| Sentry Issue | Events | Verdict | Category | Reason | GitHub Issue |",
        "| --- | ---: | --- | --- | --- | --- |",
    ]

    for iss, ev in pairs:
        res = classify_crash(iss, ev, min_events=args.min_events, ignore_threshold=bool(issue_id))
        gh_status = "—"
        if res.actionable:
            enrich_result(res, repo_root, codeowners_rules)
            if args.enable_ai:
                ai_triage_crash(res, args.ai_model, args.ai_endpoint)

        if res.actionable:
            title = render_issue_title(res)
            body = render_issue_body(res)
            if args.dry_run:
                gh_status = "dry-run (would file)"
                print("=" * 72)
                print(f"WOULD FILE: {title}")
                print("-" * 72)
                print(body)
            else:
                existing = find_existing_github_issue(args.github_repo, res.issue_id)
                if existing:
                    gh_status = f"existing: {existing}"
                else:
                    created = create_github_issue(args.github_repo, title, body, labels)
                    gh_status = f"created: {created}"

        verdict = "ACTIONABLE" if res.actionable else "SKIP"
        summary_rows.append(
            f"| [{res.issue_id}]({res.permalink}) | {res.count} | **{verdict}** | `{res.category}` | {res.reason} | {gh_status} |"
        )

    report = "\n".join(summary_rows)
    print("\n" + report)

    step_summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if step_summary:
        with open(step_summary, "a", encoding="utf-8") as fh:
            fh.write(report + "\n")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
