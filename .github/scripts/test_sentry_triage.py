#!/usr/bin/env python3
"""Focused unit tests for sentry_triage.py."""

from __future__ import annotations

import unittest
from pathlib import Path

from unittest import mock

import sentry_triage as st


def _make_event(
    frames: list[dict],
    tags: list[dict] | None = None,
    exc_type: str = "EXCEPTION_ACCESS_VIOLATION_READ",
    exc_value: str = "Fatal Error",
    signal_name: str = "",
) -> dict:
    # Sentry stores frames bottom-to-top.
    mechanism = {"type": "minidump"}
    if signal_name:
        mechanism["meta"] = {"signal": {"name": signal_name}}
    return {
        "tags": tags or [{"key": "os.name", "value": "Windows"}],
        "contexts": {"crashpad": {"_productName": "iTwin Studio", "_version": "1.15.2"}},
        "entries": [
            {
                "type": "exception",
                "data": {
                    "values": [
                        {
                            "type": exc_type,
                            "value": exc_value,
                            "mechanism": mechanism,
                            "stacktrace": {"frames": list(reversed(frames))},
                        }
                    ]
                },
            }
        ],
    }


class TestSentryTriage(unittest.TestCase):
    def test_external_connectionclient_is_filtered_as_false_positive(self) -> None:
        issue = {"id": "6868844273", "title": "SafeArrayAllocData", "count": 978, "userCount": 0}
        event = _make_event(
            [
                {"package": r"\\?\C:\app\node_modules\@bentley\connectionclient-ts\lib\CCApi.dll"},
                {"package": r"C:\Windows\System32\OLEAUT32.dll", "function": "SafeArrayAllocData"},
                {"package": r"\\?\C:\app\node_modules\@bentley\connectionclient-ts\lib\BentleyAllocator.dll"},
                {"package": r"\\?\C:\app\node_modules\@bentley\connectionclient-ts\lib\connectionclient-ts.node"},
            ]
        )
        res = st.classify_crash(issue, event, min_events=5)
        self.assertFalse(res.actionable)
        self.assertEqual(res.category, "external-addon")

    def test_oom_with_imodel_native_frame_is_filtered(self) -> None:
        issue = {"id": "7615217521", "title": "RaiseException", "count": 45, "userCount": 2}
        event = _make_event(
            [
                {"package": "libiTwinECDb.so", "function": "std::bad_alloc"},
                {"package": "libiTwinECDb.so", "function": "BentleyM0200::BeSQLite::EC::ECDb::OpenBeSQLiteDb"},
            ],
            exc_type="SIGABRT",
            exc_value="std::bad_alloc: out of memory",
        )
        res = st.classify_crash(issue, event, min_events=5)
        self.assertFalse(res.actionable)
        self.assertEqual(res.category, "oom")

    def test_k8s_sigkill_with_imodel_native_frame_is_filtered(self) -> None:
        issue = {"id": "7615217522", "title": "SIGKILL", "count": 20, "userCount": 0}
        event = _make_event(
            [{"package": "imodeljs-linux-x64.node", "function": "BentleyM0200::BeSQLite::Db::Open"}],
            exc_type="SIGKILL",
            exc_value="Killed",
            signal_name="SIGKILL",
        )
        res = st.classify_crash(issue, event, min_events=5)
        self.assertFalse(res.actionable)
        self.assertEqual(res.category, "k8s-kill")

    def test_ai_triage_can_veto_subtle_false_positive(self) -> None:
        issue = {"id": "7723069755", "title": "Crash", "count": 20, "userCount": 2}
        event = _make_event([{"package": "iTwinECPresentation.dll", "function": "BentleyM0200::Foo"}])
        res = st.classify_crash(issue, event, min_events=5)
        self.assertTrue(res.actionable)

        fake_resp = {
            "choices": [
                {
                    "message": {
                        "content": '{"actionable": false, "category": "k8s-kill", "reason": "Pod evicted during memory pressure", "analysis": ""}'
                    }
                }
            ]
        }
        with mock.patch.dict("os.environ", {"GITHUB_TOKEN": "fake"}), mock.patch.object(
            st, "http_json", return_value=fake_resp
        ):
            st.ai_triage_crash(res, st.DEFAULT_AI_MODEL, st.DEFAULT_AI_ENDPOINT)
        self.assertFalse(res.actionable)
        self.assertEqual(res.category, "k8s-kill")
        self.assertIn("Pod evicted", res.reason)

    def test_real_imodel_native_crash_is_actionable_and_normalizes_path(self) -> None:
        issue = {"id": "7723069755", "title": "BentleyM0200::BeInt64Id::{ctor}", "count": 39, "userCount": 5}
        event = _make_event(
            [
                {
                    "package": "iTwinECPresentation.dll",
                    "function": "BentleyM0200::ECPresentation::UpdateHandler::GetAffectedHierarchyLevels",
                    "filename": "UpdateHandler.cpp",
                    "lineNo": 260,
                    "absPath": r"C:\agent\_work\1\bbsrc\imodel-native\iModelCore\ECPresentation\Source\UpdateHandler.cpp",
                }
            ]
        )
        res = st.classify_crash(issue, event, min_events=5)
        self.assertTrue(res.actionable)
        self.assertEqual(res.category, "imodel-native")
        self.assertEqual(res.native_frames[0].repo_path, "iModelCore/ECPresentation/Source/UpdateHandler.cpp")

    def test_below_threshold_is_skipped_unless_overridden(self) -> None:
        issue = {"id": "999", "title": "BeSQLite crash", "count": 2, "userCount": 1}
        event = _make_event([{"package": "imodeljs-win32-x64.node", "function": "BentleyM0200::BeSQLite::Db::Open"}])
        self.assertFalse(st.classify_crash(issue, event, min_events=5).actionable)
        self.assertEqual(st.classify_crash(issue, event, min_events=5).category, "below-threshold")
        self.assertTrue(st.classify_crash(issue, event, min_events=5, ignore_threshold=True).actionable)

    def test_codeowners_last_match_wins(self) -> None:
        rules = [
            ("*", ["@iTwin/itwinjs-core-admins"]),
            ("/iModelCore/ECPresentation/", ["@iTwin/itwinjs-core-presentation"]),
            ("/iModelCore/iModelPlatform/", ["@khanaffan"]),
            ("/iModelCore/iModelPlatform/**/*Render*.*", ["@markschlosseratbentley"]),
        ]
        self.assertEqual(
            st.resolve_owners(["iModelCore/ECPresentation/Source/UpdateHandler.cpp"], rules),
            ["@iTwin/itwinjs-core-presentation"],
        )
        self.assertEqual(
            st.resolve_owners(["iModelCore/iModelPlatform/PrivateApi/RenderScene.cpp"], rules),
            ["@markschlosseratbentley"],
        )

    def test_electron_host_and_system_only_are_filtered(self) -> None:
        issue = {"id": "6092252553", "title": "v8::internal::ScopeIterator::NeedsContext", "count": 100, "userCount": 5}
        ev_host = _make_event([{"package": r"C:\app\iTwinStudio.exe", "function": "v8::internal::ScopeIterator::NeedsContext"}])
        res_host = st.classify_crash(issue, ev_host, min_events=5)
        self.assertFalse(res_host.actionable)
        self.assertEqual(res_host.category, "electron-host")

        ev_sys = _make_event([{"package": r"C:\Windows\System32\KERNELBASE.dll", "function": "RaiseException"}])
        res_sys = st.classify_crash(issue, ev_sys, min_events=5)
        self.assertFalse(res_sys.actionable)
        self.assertEqual(res_sys.category, "system-only")

    def test_render_issue_body_contains_dedup_marker(self) -> None:
        issue = {"id": "7723069755", "title": "Crash", "count": 10, "userCount": 2}
        event = _make_event([{"package": "iTwinECPresentation.dll", "function": "BentleyM0200::Foo"}])
        res = st.classify_crash(issue, event, min_events=5)
        body = st.render_issue_body(res)
        self.assertIn("<!-- sentry-issue-id: 7723069755 -->", body)


if __name__ == "__main__":
    unittest.main()
