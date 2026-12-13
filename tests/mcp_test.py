"""Protocol test for `fsscan mcp` (run by CI). Usage: python -I tests/mcp_test.py <fsscan.exe> <test folder> [<non-ASCII folder>]"""
import json
import subprocess
import sys

sys.stdout.reconfigure(errors="backslashreplace")  # CI consoles may not print every name

exe, folder = sys.argv[1], sys.argv[2]
uni = sys.argv[3] if len(sys.argv) > 3 else None
META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {},
        "io.modelcontextprotocol/clientInfo": {"name": "test", "version": "0"}}

msgs = [
    {"jsonrpc": "2.0", "id": 1, "method": "initialize",
     "params": {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "0"}}},
    {"jsonrpc": "2.0", "method": "notifications/initialized"},
    {"jsonrpc": "2.0", "id": "s-2", "method": "ping"},
    {"jsonrpc": "2.0", "id": 3, "method": "tools/list"},
    {"jsonrpc": "2.0", "id": 4, "method": "tools/call", "params": {"name": "disk_usage_top", "arguments": {"path": folder, "depth": 1}}},
    {"jsonrpc": "2.0", "id": 5, "method": "tools/call", "params": {"name": "find_files", "arguments": {"path": folder, "patterns": ["*.cpp", "*.h"], "min_size": "1KB", "newer": "3650d"}}},
    {"jsonrpc": "2.0", "id": 6, "method": "tools/call", "params": {"name": "list_files", "arguments": {"path": folder, "limit": 3}}},
    {"jsonrpc": "2.0", "id": 7, "method": "tools/call", "params": {"name": "disk_usage_top", "arguments": {"path": "relative\\dir"}}},
    {"jsonrpc": "2.0", "id": 8, "method": "tools/call", "params": {"name": "disk_usage_top", "arguments": {"path": folder, "bogus": 1}}},
    {"jsonrpc": "2.0", "id": 9, "method": "tools/call", "params": {"name": "no_such_tool", "arguments": {}}},
    {"jsonrpc": "2.0", "id": 10, "method": "resources/list"},
    "this is not json",
    {"jsonrpc": "2.0", "id": 11, "method": "tools/call", "params": {"name": "find_files", "arguments": {"path": folder, "patterns": ["*"], "min_size": "lots"}}},
    {"jsonrpc": "2.0", "id": 12, "method": "tools/call", "params": {"name": "disk_usage_top", "arguments": {"path": folder + "\\does-not-exist"}}},
    {"jsonrpc": "2.0", "id": 13, "method": "server/discover", "params": {"_meta": META}},
    {"jsonrpc": "2.0", "id": 14, "method": "tools/list", "params": {"_meta": META}},
    {"jsonrpc": "2.0", "id": 15, "method": "tools/list", "params": {"_meta": dict(META, **{"io.modelcontextprotocol/protocolVersion": "2099-01-01"})}},
    {"jsonrpc": "2.0", "id": 16, "method": "tools/call", "params": {"_meta": META, "name": "disk_usage_top", "arguments": {"path": folder, "depth": 0}}},
    {"jsonrpc": "2.0", "id": 17, "method": "initialize", "params": {"protocolVersion": "1999-01-01", "capabilities": {}}},
    {"jsonrpc": "2.0", "id": 18, "method": "tools/call", "params": {"name": "find_files", "arguments": {"path": folder}}},
]
if uni:
    msgs.append({"jsonrpc": "2.0", "id": 19, "method": "tools/call", "params": {"name": "list_files", "arguments": {"path": uni}}})

data = "".join((m if isinstance(m, str) else json.dumps(m, ensure_ascii=False)) + "\n" for m in msgs).encode("utf-8")
p = subprocess.run([exe, "mcp"], input=data, capture_output=True, timeout=120)
out_lines = p.stdout.decode("utf-8").split("\n")
assert out_lines[-1] == "", "stdout must end with a newline"
resp = {}
for ln in out_lines[:-1]:
    r = json.loads(ln)  # every stdout line must be one JSON message
    assert r["jsonrpc"] == "2.0"
    resp[json.dumps(r["id"])] = r
fails = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        fails.append(what)


def res(i):
    return resp.get(json.dumps(i), {})


def tool(i):
    r = res(i).get("result", {})
    c = r.get("content", [{}])[0]
    return r, c.get("text", "")


check(p.returncode == 0, "exit code 0 after stdin EOF (got %s)" % p.returncode)
check(res(1).get("result", {}).get("protocolVersion") == "2025-06-18", "initialize echoes a supported version")
check(res(1)["result"]["serverInfo"]["name"] == "fsscan" and "tools" in res(1)["result"]["capabilities"], "serverInfo and tools capability")
check(res("s-2").get("result") == {}, "ping with a string id")
tools = res(3).get("result", {}).get("tools", [])
check([t["name"] for t in tools] == ["disk_usage_top", "find_files", "list_files"], "tools/list names")
check(all(t["annotations"]["readOnlyHint"] is True and t["inputSchema"]["type"] == "object" for t in tools), "read-only annotations, object schemas")
check("resultType" not in res(3)["result"], "legacy results carry no resultType")
r, t = tool(4)
j = json.loads(t)
check(r.get("isError") is False and j["command"] == "top" and j["items"][0]["depth"] == 0, "disk_usage_top result (%s, %d items)" % (j.get("mode"), j.get("count", 0)))
r, t = tool(5)
j = json.loads(t)
check(r.get("isError") is False and j["count"] >= 3 and all(i["path"].lower().endswith((".cpp", ".h")) for i in j["items"]) and "modified" in j["items"][0] and "time_unreadable" in j, "find_files with patterns, min_size, newer (%d matches)" % j.get("matches", 0))
r, t = tool(6)
j = json.loads(t)
check(j["count"] == 3 and j.get("truncated") is True, "list_files limit 3 -> truncated")
r, t = tool(7)
check(r.get("isError") is True and "absolute" in t, "relative path -> tool error")
r, t = tool(8)
check(r.get("isError") is True and "unknown argument 'bogus'" in t, "unknown argument -> tool error")
check(res(9).get("error", {}).get("code") == -32602, "unknown tool -> -32602")
check(res(10).get("error", {}).get("code") == -32601, "unknown method -> -32601")
check(resp.get("null", {}).get("error", {}).get("code") == -32700, "unparsable line -> -32700 with id null")
r, t = tool(11)
check(r.get("isError") is True and "min_size" in t, "bad size -> tool error")
r, t = tool(12)
check(r.get("isError") is True and "cannot open" in t, "missing folder -> tool error: " + t[:80])
d = res(13).get("result", {})
check(d.get("resultType") == "complete" and d.get("supportedVersions") == ["2026-07-28"] and d["_meta"]["io.modelcontextprotocol/serverInfo"]["name"] == "fsscan", "server/discover (2026-07-28)")
check(res(14).get("result", {}).get("resultType") == "complete" and len(res(14)["result"]["tools"]) == 3, "modern tools/list carries resultType")
e = res(15).get("error", {})
check(e.get("code") == -32022 and e.get("data", {}).get("requested") == "2099-01-01", "unsupported _meta version -> -32022")
r, t = tool(16)
check(r.get("resultType") == "complete" and r.get("isError") is False and json.loads(t)["count"] == 1, "modern tools/call")
check(res(17).get("result", {}).get("protocolVersion") == "2025-11-25", "unknown initialize version -> newest legacy")
r, t = tool(18)
check(r.get("isError") is True and "patterns" in t, "find_files without patterns -> tool error")
if uni:
    r, t = tool(19)
    j = json.loads(t) if not r.get("isError") else {}
    check(r.get("isError") is False and j["count"] >= 1 and "\\u" in t, "non-ASCII folder name in and out: " + t[:120])
check(len(out_lines) - 1 == len(resp), "one answer per request, no extra lines (%d lines)" % (len(out_lines) - 1))
check(b"\n" not in p.stdout[:-1].replace(b"}\n{", b""), "no raw newline inside a message")
print("stderr:", p.stderr.decode("utf-8", "replace")[-600:])
print("FAILED: %d" % len(fails) if fails else "ALL PASSED")
sys.exit(1 if fails else 0)
