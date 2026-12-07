"""The COBI probe - run with:
python3 tests/test_cobi_probe.py

Issue #101: Bosch answers both COBI lists with a bare 400 "Error" although the
request matches Bosch's own description (no parameters). Every other Bosch list
the integration reads takes limit/offset, so the gateway may want them here
too. cobi.fetch_with_probe tries a short list of query variants after a 400,
keeps the first that works, pages through a list fetched with limit/offset,
and records every attempt for the diagnostics.
"""
import asyncio
import importlib.util
from pathlib import Path

_ROOT = Path(__file__).resolve().parent.parent
_spec = importlib.util.spec_from_file_location(
    "cobi", _ROOT / "custom_components" / "ha_bosch_ebike" / "cobi.py"
)
cobi = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(cobi)


class FakeResponseError(Exception):
    def __init__(self, status, body=""):
        super().__init__(f"{status}, message='x'")
        self.status = status
        self.body = body


BAD = '{"errors":[{"code":400,"title":"BAD_REQUEST","detail":"Error"}]}'


class FakeGet:
    """A _get stand-in: answers per full path, records every call."""

    def __init__(self, answers):
        self.answers = answers
        self.calls = []

    async def __call__(self, path):
        self.calls.append(path)
        answer = self.answers.get(path, FakeResponseError(400, BAD))
        if isinstance(answer, BaseException):
            raise answer
        return answer


def _run(get, path, key, state):
    return asyncio.run(cobi.fetch_with_probe(get, path, key, state))


def test_plain_request_that_works_sends_no_variant():
    get = FakeGet({"/cobi/v1/hubs": {"hubs": [{"serialNumber": "x"}]}})
    state = {}
    items = _run(get, "/cobi/v1/hubs", "hubs", state)
    assert items == [{"serialNumber": "x"}]
    assert get.calls == ["/cobi/v1/hubs"]
    assert state["query"] == ""
    assert [a["result"] for a in state["attempts"]] == ["ok"]


def test_400_moves_on_to_the_next_variant_and_remembers_it():
    good = "/cobi/v1/hubs?limit=100&offset=0"
    get = FakeGet({good: {"hubs": [{"serialNumber": "x"}]}})
    state = {}
    items = _run(get, "/cobi/v1/hubs", "hubs", state)
    assert items == [{"serialNumber": "x"}]
    assert get.calls == ["/cobi/v1/hubs", good]
    assert state["query"] == "?limit=100&offset=0"
    assert [a["result"] for a in state["attempts"]] == [400, "ok"]
    assert "BAD_REQUEST" in state["attempts"][0]["reply"]
    # The next poll starts with the variant that worked.
    get.calls.clear()
    _run(get, "/cobi/v1/hubs", "hubs", state)
    assert get.calls == [good]


def test_every_variant_refused_raises_the_plain_request_error():
    get = FakeGet({})
    state = {}
    try:
        _run(get, "/cobi/v1/activities", "activities", state)
    except FakeResponseError as err:
        assert err.status == 400
    else:
        raise AssertionError("expected the 400 of the plain request")
    assert get.calls[0] == "/cobi/v1/activities"
    assert len(get.calls) == len(cobi.PROBE_QUERIES)
    assert len(state["attempts"]) == len(cobi.PROBE_QUERIES)
    assert all(a["result"] == 400 for a in state["attempts"])
    assert state.get("query") is None


def test_other_errors_do_not_probe():
    for err in (FakeResponseError(401), FakeResponseError(500), TimeoutError()):
        get = FakeGet({"/cobi/v1/hubs": err})
        try:
            _run(get, "/cobi/v1/hubs", "hubs", {})
        except type(err):
            pass
        else:
            raise AssertionError("expected the error to propagate")
        assert get.calls == ["/cobi/v1/hubs"], get.calls


def test_remembered_variant_that_starts_failing_probes_again():
    plain = "/cobi/v1/hubs"
    get = FakeGet({plain: {"hubs": []}})
    state = {"query": "?limit=100&offset=0"}
    assert _run(get, plain, "hubs", state) == []
    assert get.calls == [plain + "?limit=100&offset=0", plain]
    assert state["query"] == ""


def test_limit_offset_variant_pages_through_the_list():
    base = "/cobi/v1/activities"
    page1 = [{"id": str(i)} for i in range(100)]
    page2 = [{"id": "last"}]
    get = FakeGet({
        base + "?limit=100&offset=0": {"activities": page1},
        base + "?limit=100&offset=100": {"activities": page2},
    })
    state = {}
    items = _run(get, base, "activities", state)
    assert len(items) == 101 and items[-1] == {"id": "last"}
    assert get.calls[-1] == base + "?limit=100&offset=100"


def test_paging_stops_at_the_page_cap():
    base = "/cobi/v1/activities"
    full = {"activities": [{"id": "x"}] * 100}
    answers = {base + f"?limit=100&offset={o}": full for o in range(0, 100 * 60, 100)}
    get = FakeGet(answers)
    items = _run(get, base, "activities", {})
    assert len(items) == 100 * cobi.MAX_PAGES


def test_probe_summary_has_no_timestamps_and_scrubs_replies():
    state = {"query": None, "attempts": [
        {"query": "", "result": 400, "reply": "x"},
        {"query": "?limit=100&offset=0", "result": "ok", "reply": None},
    ]}
    summary = cobi.probe_summary({"hubs": state})
    assert summary["hubs"]["working_query"] is None
    assert summary["hubs"]["attempts"][1] == {"query": "?limit=100&offset=0", "result": "ok", "reply": None}
    assert summary["activities"] is None


if __name__ == "__main__":
    tests = [(n, f) for n, f in sorted(globals().items()) if n.startswith("test_") and callable(f)]
    failed = 0
    for name, fn in tests:
        try:
            fn()
            print(f"PASS {name}")
        except Exception as err:  # noqa: BLE001
            failed += 1
            print(f"FAIL {name}: {type(err).__name__}: {err}")
    print(f"{len(tests) - failed}/{len(tests)} passed")
    raise SystemExit(1 if failed else 0)
