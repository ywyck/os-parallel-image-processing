"""Live Server tests, run before E2E jobs; Python standard library only."""
import argparse
import json
from pathlib import Path
import urllib.request
import urllib.error


def request(base, path, token=None, method="GET", status=200):
    headers = {"Authorization": "Bearer " + token} if token else {}
    req = urllib.request.Request(base + path, headers=headers, method=method)
    try:
        response = urllib.request.urlopen(req, timeout=15)
    except urllib.error.HTTPError as exc:
        response = exc
    with response:
        body = response.read()
        assert response.status == status, (path, response.status, status, body)
    if method == "HEAD":
        return None
    result = json.loads(body)
    if status != 200:
        assert "error" in result, result
    return result


def validate(x):
    assert x["schema_version"] == 1
    assert isinstance(x["mount_generation"], str) and x["mount_generation"].isdigit()
    if "regions" in x:
        end = 0
        assert [r["type"] for r in x["regions"]] == ["superblock", "inode_bitmap", "block_bitmap", "inode_table", "data"]
        for r in x["regions"]:
            assert r["start_block"] == end and r["block_count"] > 0
            assert r["byte_size"] == r["block_count"] * x["block_size"]
            end += r["block_count"]
        assert end == x["total_blocks"]
        assert x["disk_bytes"] == end * x["block_size"]
        assert x["data_blocks"] == x["regions"][-1]["block_count"]
        assert x["used_data_blocks"] + x["free_blocks"] == x["data_blocks"]
        assert x["data_bytes"] == x["data_blocks"] * x["block_size"]
        assert x["used_data_bytes"] + x["free_data_bytes"] == x["data_bytes"]
        assert x["allocated_inodes"] + x["free_inodes"] == x["inode_count"]
        assert abs(x["data_utilization"] - x["used_data_blocks"] / x["data_blocks"]) < 1e-10
    else:
        assert x["kind"] in ("block", "inode")
        assert x["allocated_count"] + x["free_count"] == x["count"]
        if x["mode"] == "aggregate":
            end, used = x["start"], 0
            assert 1 <= len(x["buckets"]) <= 512
            for b in x["buckets"]:
                assert b["start"] == end and b["count"] > 0
                assert b["allocated_count"] + b["free_count"] == b["count"]
                end += b["count"]
                used += b["allocated_count"]
            assert end == x["start"] + x["count"] and used == x["allocated_count"]
        else:
            assert x["mode"] == "detail" and len(x["states"]) == x["count"]
            assert all(type(v) is int and v in (0, 1) for v in x["states"])
            assert sum(x["states"]) == x["allocated_count"]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--base", required=True)
    base = parser.parse_args().base.rstrip("/")
    admin = request(base, "/api/login?user=admin&pass=admin123")["token"]
    user = request(base, "/api/login?user=alice&pass=alice123")["token"]
    overview = request(base, "/api/fs/overview", admin)
    validate(overview)
    samples = {"overview": overview}
    request(base, "/api/fs/overview?generation=" + overview["mount_generation"], admin)
    request(base, "/api/fs/overview?count=1", admin, status=400)
    request(base, "/api/fs/overview?generation=1&generation=1", admin, status=400)
    for route in ("overview", "blocks", "inodes"):
        query = "" if route == "overview" else "?mode=detail&start=0&count=1"
        url = "/api/fs/" + route + query
        request(base, url, status=401)
        request(base, url, "invalid-token", status=401)
        request(base, url, user, status=403)
        for method in ("POST", "PUT", "DELETE", "OPTIONS"):
            request(base, url, admin, method=method, status=405)
        sep = "&" if query else "?"
        request(base, url + sep + "generation=" + str(int(overview["mount_generation"]) + 1), admin, status=409)
    for route, total in (("blocks", overview["total_blocks"]), ("inodes", overview["inode_count"])):
        count = min(total, 128)
        prefix = "/api/fs/" + route
        detail = request(base, prefix + f"?mode=detail&start=0&count={count}", admin)
        aggregate = request(base, prefix + f"?mode=aggregate&start=0&count={count}&buckets=7", admin)
        validate(detail); validate(aggregate)
        for b in aggregate["buckets"]:
            assert sum(detail["states"][b["start"]:b["start"]+b["count"]]) == b["allocated_count"]
        samples[route + "-detail"] = detail
        samples[route + "-aggregate"] = aggregate
        for query in ("", "mode=bad&start=0&count=1", "mode=detail&count=1", "mode=detail&start=0&count=", "mode=detail&start=-1&count=1", "mode=detail&start=1.0&count=1", "mode=detail&start=0x1&count=1", "mode=detail&start=4294967296&count=1", "mode=detail&start=0&count=1&count=2", "mode=detail&start=0&count=0", "mode=aggregate&start=0&count=1&buckets=0", "mode=detail&start=0&count=4097", "mode=aggregate&start=0&count=1048577&buckets=1", "mode=aggregate&start=0&count=1&buckets=513", "mode=detail&start=0&count=1&buckets=1", "mode=aggregate&start=0&count=1", "mode=detail&start=%30&count=1", "mode=detail&start=0%00&count=1", "mode=detail&start=0&count=1&generation=18446744073709551616", "mode=detail&start=0&count=1&&", f"mode=detail&start={total}&count=1", "mode=detail&start=0&count=1&" + "x"*600):
            request(base, prefix + "?" + query, admin, status=400)
    large = request(base, "/api/fs/blocks?mode=aggregate&start=0&count=4097&buckets=128", admin)
    validate(large)
    mocks = {"fs-overview.json": "overview", "fs-blocks-aggregate.json": "blocks-aggregate", "fs-blocks-detail.json": "blocks-detail", "fs-inodes.json": "inodes-detail"}
    for name, sample in mocks.items():
        mock = json.loads((Path("docs/mock") / name).read_text())
        validate(mock)
        assert mock.keys() == samples[sample].keys()
    for _ in range(10):
        validate(request(base, "/api/fs/overview", admin))
    print("Filesystem HTTP tests passed")


if __name__ == "__main__":
    main()
