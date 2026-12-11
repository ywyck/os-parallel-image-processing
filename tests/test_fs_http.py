"""Live Server tests, run before E2E jobs; Python standard library only."""
import argparse
import json
from pathlib import Path
import urllib.request
import urllib.error
from urllib.parse import quote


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


def p2_validate(x):
    assert x["schema_version"] == 1
    for key in ("mount_generation", "inode_generation"):
        assert isinstance(x[key], str) and x[key].isdigit() and int(x[key]) > 0
    assert x["path"].startswith("/") and x["inode"] > 0
    if "direct" in x:
        assert len(x["direct"]) == x["direct_count"] == 12
        assert x["indirect_entries"] == 1024
        assert x["logical_blocks"] == (x["size_bytes"] + 4095) // 4096
        assert all(v is None or type(v) is int and v > 0 for v in x["direct"])
        if x["allocated_total_blocks"] is not None:
            assert x["allocated_total_blocks"] == x["allocated_data_blocks"] + x["allocated_index_blocks"]
    if "total_slots" in x:
        assert x["start"] <= x["next_start"] <= x["total_slots"]
        assert x["has_more"] == (x["next_start"] < x["total_slots"])
        for e in x["entries"]:
            assert x["start"] <= e["slot"] < x["next_start"] and e["name"] not in (".", "..")
            assert e["type"] in ("file", "directory")
    if "index_block" in x:
        assert x["total_entries"] == 1024
        assert len(x["entries"]) == (x["count"] if x["index_block"] else 0)
    if "mappings" in x:
        for m in x["mappings"]:
            assert m["file_offset"] == m["logical_block"] * 4096
            assert m["allocated"] == (m["physical_block"] is not None)
            assert len(m["index_path"]) <= 2


def p2_tests(base, admin, user, job=None, tile=0):
    def get(route, query, status=200):
        return request(base, "/api/fs/" + route + "?" + query, admin, status=status)
    routes = {"directory": "path=%2F", "inode": "path=%2F", "index": "path=%2F&level=single&start=0&count=1", "mapping": "path=%2F&offset=0", "job-storage": "job=4294967295"}
    for route, query in routes.items():
        url = "/api/fs/" + route + "?" + query
        request(base, url, status=401)
        request(base, url, user, status=403)
        request(base, url, admin, method="POST", status=405)
    root = get("inode", "path=%2F&include_counts=1"); p2_validate(root)
    assert root["type"] == "directory" and root["allocated_data_blocks"] > 0
    default = get("inode", "path=/"); assert default["allocated_total_blocks"] is None
    directory = get("directory", "path=/&start=0&limit=1"); p2_validate(directory)
    assert directory["entries"] == [] and directory["next_start"] == 1
    start = 0
    while True:
        page = get("directory", f"path=/&start={start}&limit=2"); p2_validate(page)
        if not page["has_more"]: break
        assert page["next_start"] > start
        start = page["next_start"]
    index = get("index", "path=/&level=single&start=0&count=1"); p2_validate(index)
    mapping = get("mapping", "path=/&logical_start=0&count=1"); p2_validate(mapping)
    assert mapping["mappings"][0]["physical_block"] == root["direct"][0]
    get("inode", "path=/&generation=0", 409)
    get("inode", "path=/&generation=" + str(int(root["mount_generation"])+1), 409)
    for route in ("inode", "directory"):
        identity=f'&inode={root["inode"]}&inode_generation={root["inode_generation"]}'
        get(route,"path=/"+identity)
        get(route,"path=/&inode=4294967295&inode_generation=1",409)
        get(route,"path=/&inode=1",400)
        get(route,"path=/&inode_generation=1",400)
    ident = f'&inode={root["inode"]}&inode_generation={root["inode_generation"]}'
    get("mapping", "path=/&offset=0" + ident)
    get("mapping", "path=/&offset=0&inode=4294967295&inode_generation=1", 409)
    for query in ("path=%", "path=%GG", "path=%2F%00", "path=%2F%0A", "path=relative", "path=/%FF", "path=/%C0%AF", "path=//jobs", "path=/jobs/../", "path=/./jobs", "path=/jobs/", "path=/&path=/", "path=/&unknown=1", "path=/&generation=%31", "path=/&generation=-1", "path=/&include_counts=2", "path=/&", "path=/" + "a"*600):
        get("inode", query, 400)
    get("inode", "path=/%252F", 404)  # exactly once: literal %2F component
    get("inode", "path=/%E6%B5%8B%E8%AF%95", 404)  # valid UTF-8, absent
    for route, query in (("directory", "path=/&limit=257"), ("index", "path=/&level=single&start=1023&count=2"), ("index", "path=/&level=double_child&start=0&count=1"), ("mapping", "path=/&offset=0&count=1"), ("mapping", "path=/&logical_start=0&count=257"), ("mapping", "path=/&offset=18446744073709551616"), ("mapping", "path=/&offset=0&inode=1"), ("mapping", f'path=/&offset={root["size_bytes"]}')):
        get(route, query, 400)
    get("job-storage", "job=4294967295", 404)
    samples = {"directory": directory, "inode": root, "index-single": index, "mapping": mapping}
    for level in ("double_root", "double_child"):
        query = f"path=/&level={level}&start=0&count=1" + ("&child=0" if level == "double_child" else "")
        samples["index-"+level.replace("_", "-")] = get("index", query)
    if job is not None:
        location = get("job-storage", f"job={job}"); p2_validate(location)
        assert location["type"] == "directory" and location["tile"] is None
        location = get("job-storage", f"job={job}&tile={tile}"); p2_validate(location)
        assert location["committed"] and location["path"] == f"/jobs/{job}/blocks/t{tile}.blk"
        n = get("inode", "path=" + quote(location["path"], safe="") + "&include_counts=1"); p2_validate(n)
        assert n["inode"] == location["inode"] and n["commit_flag"] == 1 and n["type"] == "file"
        get("job-storage", f"job={job}&tile=4294967295", 400)
        # Walk real mapping through the returned inode and index pages.
        for logical in (0, 11, 12, 1036):
            if logical >= n["logical_blocks"]: continue
            entry = get("mapping", f'path={quote(n["path"], safe="")}&logical_start={logical}&count=1')["mappings"][0]
            if logical < 12:
                assert entry["physical_block"] == n["direct"][logical]
            else:
                level = "single" if logical < 1036 else "double_child"
                child = (logical-1036)//1024 if logical >= 1036 else 0
                slot = logical-12 if logical < 1036 else (logical-1036)%1024
                query = f'path={quote(n["path"], safe="")}&level={level}&start={slot}&count=1' + (f"&child={child}" if level == "double_child" else "")
                ix = get("index", query)
                assert entry["physical_block"] == (ix["entries"][0]["target_block"] if ix["index_block"] else None)
        samples["job-storage"] = location
    for name, sample in samples.items():
        mock = json.loads((Path("docs/mock") / ("fs-" + name + ".json")).read_text(encoding="utf-8"))
        p2_validate(mock); assert mock.keys() == sample.keys(), name


def cache_validate(x):
    for k in ("mount_generation", "stats_generation", "accesses", "reads", "hits", "misses", "writes", "evictions", "backend_reads", "backend_writes", "read_errors", "write_errors"):
        assert isinstance(x[k], str) and x[k].isdigit(), k
    assert x["used"] <= x["capacity"] and x["enabled"] == (x["capacity"] > 0)
    assert int(x["reads"]) == int(x["hits"]) + int(x["misses"])
    assert int(x["accesses"]) == int(x["reads"]) + int(x["writes"])
    assert x["policy"] == "LRU" and x["write_policy"] == "write_through"
    for k in ("reads", "hits", "misses"):
        assert sum(int(v[k]) for v in x["classes"].values()) == int(x[k])
    for obj in [x] + list(x["classes"].values()):
        reads = int(obj["reads"])
        assert (obj["hit_rate"] is None) if not reads else abs(obj["hit_rate"] - int(obj["hits"])/reads) < 1e-10
    assert (x["occupancy_rate"] is None) if not x["capacity"] else abs(x["occupancy_rate"]-x["used"]/x["capacity"]) < 1e-10
    q=x["queue"]; items=q["head"]+q["tail"]
    assert q["order"] == "MRU_to_LRU" and q["total"] == x["used"] == len(items)+q["omitted"]
    assert len(set(items)) == len(items)


def cache_tests(base, admin, user):
    url="/api/fs/cache"
    request(base,url,status=401);request(base,url,user,status=403)
    request(base,url,admin,method="POST",status=405)
    a=request(base,url,admin);cache_validate(a)
    for query in ("head_limit=129", "tail_limit=-1", "head_limit=1.0", "head_limit=%31", "head_limit=", "head_limit=1&head_limit=2", "foo=1", "generation=18446744073709551616", "head_limit=0&"):
        request(base,url+"?"+query,admin,status=400)
    request(base,url+"?generation=0",admin,status=409)
    request(base,url+"?generation="+a["mount_generation"],admin)
    for h,t in ((0,0),(128,128),(3,2)):
        b=request(base,url+f"?head_limit={h}&tail_limit={t}",admin);cache_validate(b)
        assert len(b["queue"]["head"])<=h and len(b["queue"]["tail"])<=t
    b=request(base,url,admin)
    assert {k:v for k,v in a.items() if k!="snapshot_ms"} == {k:v for k,v in b.items() if k!="snapshot_ms"}
    for name in ("fs-cache", "fs-cache-disabled", "fs-cache-no-reads"):
        mock=json.loads(Path("docs/mock",name+".json").read_text(encoding="utf-8"));cache_validate(mock);assert mock.keys()==a.keys()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--base", required=True)
    parser.add_argument("--cache-baseline")
    parser.add_argument("--pending-job", type=int)
    parser.add_argument("--job", type=int)
    parser.add_argument("--tile", type=int, default=0)
    args = parser.parse_args()
    base = args.base.rstrip("/")
    admin = request(base, "/api/login?user=admin&pass=admin123")["token"]
    user = request(base, "/api/login?user=alice&pass=alice123")["token"]
    if args.pending_job is not None:
        try:
            assert request(base,"/api/state",admin)["paused"] is True
            request(base,"/api/fs/check?action=check",admin,method="POST",status=409)
            request(base,"/api/fs/check?action=repair",admin,method="POST",status=409)
            location=request(base,f"/api/fs/job-storage?job={args.pending_job}",admin)
            assert location["type"] == "directory"
            request(base,f"/api/fs/job-storage?job={args.pending_job}&tile=0",admin,status=404)
            if args.cache_baseline:
                Path(args.cache_baseline).write_text(json.dumps(request(base,"/api/fs/cache",admin)))
            print("Filesystem uncommitted tile HTTP test passed")
        finally:
            request(base,"/api/admin?cmd=resume",admin)
        return
    if args.job is not None:
        p2_tests(base, admin, user, args.job, args.tile)
        if args.cache_baseline:
            before=json.loads(Path(args.cache_baseline).read_text())
            after=request(base,"/api/fs/cache",admin);cache_validate(after)
            assert before["mount_generation"]==after["mount_generation"] and before["stats_generation"]==after["stats_generation"]
            assert int(after["accesses"])>int(before["accesses"]) and int(after["writes"])>int(before["writes"])
        print("Filesystem P2 committed-job HTTP tests passed")
        return
    request(base,"/api/fs/check?action=check",method="POST",status=401)
    request(base,"/api/fs/check?action=check",user,method="POST",status=403)
    request(base,"/api/fs/check?action=check",admin,status=405)
    for bad in ("", "action=bad", "action=repair&extra=1", "action=check&action=repair"):
        request(base,"/api/fs/check?"+bad,admin,method="POST",status=400)
    checked=request(base,"/api/fs/check?action=check",admin,method="POST")
    assert checked["schema_version"]==1 and checked["clean"] and not checked["repair"]
    assert checked["before_errors"]==0 and checked["backup_path"]==""
    repaired=request(base,"/api/fs/check?action=repair",admin,method="POST")
    assert repaired["clean"] and repaired["repair"] and repaired["remaining_errors"]==0
    assert ".pre-repair-" in repaired["backup_path"]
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
    p2_tests(base, admin, user)
    cache_tests(base, admin, user)
    print("Filesystem HTTP tests passed")


if __name__ == "__main__":
    main()
