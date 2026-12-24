#!/usr/bin/env python3
"""把 JT-Player 发布包同步到 Gitee Release（afo/JT-Player）。

用法: sync-gitee-release.py <tag> <zip路径>
令牌从环境变量 GITEE_TOKEN 读（GitHub Actions Secrets），不落盘不打印。
幂等：Gitee 上已有同名附件则跳过；Release 不存在则创建。
"""
import json
import os
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid

OWNER = "afo"
REPO = "JT-Player"
API = "https://gitee.com/api/v5"
TOKEN = os.environ.get("GITEE_TOKEN", "").strip()


def api(method, path, body=None, timeout=60):
    url = f"{API}{path}?access_token={urllib.parse.quote(TOKEN)}"
    data = None
    headers = {"Accept": "application/json"}
    if body is not None:
        data = json.dumps(body).encode()
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read()
            return resp.status, json.loads(raw) if raw else None
    except urllib.error.HTTPError as e:
        raw = e.read()
        try:
            return e.code, json.loads(raw) if raw else None
        except json.JSONDecodeError:
            return e.code, raw.decode(errors="replace")


def find_release(tag):
    status, data = api("GET", f"/repos/{OWNER}/{REPO}/releases?per_page=100")
    if status != 200 or not isinstance(data, list):
        raise SystemExit(f"查 Gitee Release 列表失败: HTTP {status} {data}")
    for rel in data:
        if rel.get("tag_name") == tag:
            return rel
    return None


def ensure_release(tag):
    rel = find_release(tag)
    if rel:
        print(f"Gitee Release {tag} 已存在 id={rel['id']}")
        return rel["id"]
    status, data = api("POST", f"/repos/{OWNER}/{REPO}/releases", {
        "tag_name": tag,
        "name": f"JT Player {tag} (x64)",
        "body": f"JT Player {tag}（x64）。更新包与 GitHub Release 一致。",
        "target_commitish": "win32-d2d",
    })
    if status not in (200, 201) or not isinstance(data, dict) or "id" not in data:
        raise SystemExit(f"建 Gitee Release {tag} 失败: HTTP {status} {data}")
    print(f"已建 Gitee Release {tag} id={data['id']}")
    return data["id"]


def list_assets(release_id):
    status, data = api(
        "GET", f"/repos/{OWNER}/{REPO}/releases/{release_id}/attach_files")
    if status != 200 or not isinstance(data, list):
        raise SystemExit(f"查 Gitee 附件失败: HTTP {status} {data}")
    return data


def upload(release_id, zip_path):
    name = os.path.basename(zip_path)
    boundary = "----jt" + uuid.uuid4().hex
    with open(zip_path, "rb") as f:
        payload = f.read()
    head = (
        f"--{boundary}\r\n"
        f'Content-Disposition: form-data; name="file"; filename="{name}"\r\n'
        "Content-Type: application/zip\r\n\r\n"
    ).encode()
    tail = f"\r\n--{boundary}--\r\n".encode()
    body = head + payload + tail
    url = (f"{API}/repos/{OWNER}/{REPO}/releases/{release_id}/attach_files"
           f"?access_token={urllib.parse.quote(TOKEN)}")
    req = urllib.request.Request(url, data=body, method="POST", headers={
        "Content-Type": f"multipart/form-data; boundary={boundary}",
        "Content-Length": str(len(body)),
    })
    print(f"上传 {name}（{len(payload)} 字节）到 Gitee Release {release_id} …")
    try:
        with urllib.request.urlopen(req, timeout=1800) as resp:
            raw = resp.read()
            print(f"上传响应 HTTP {resp.status}: {raw[:200]!r}")
            return resp.status
    except urllib.error.HTTPError as e:
        print(f"上传失败 HTTP {e.code}: {e.read()[:300]!r}")
        return e.code


def main():
    if len(sys.argv) != 3:
        raise SystemExit("用法: sync-gitee-release.py <tag> <zip路径>")
    tag, zip_path = sys.argv[1], sys.argv[2]
    if not TOKEN:
        raise SystemExit("缺 GITEE_TOKEN（GitHub 仓库 Secrets 未加或为空）")
    if not os.path.isfile(zip_path):
        raise SystemExit(f"找不到发布包: {zip_path}")
    name = os.path.basename(zip_path)
    release_id = ensure_release(tag)
    for attempt in range(1, 4):
        assets = list_assets(release_id)
        if any(a.get("name") == name for a in assets):
            print(f"Gitee 已有附件 {name}，跳过上传")
            return
        status = upload(release_id, zip_path)
        assets = list_assets(release_id)
        if any(a.get("name") == name for a in assets):
            print(f"同步完成: Gitee {tag} 已有 {name}")
            return
        print(f"第 {attempt} 次上传后附件列表仍无 {name}（HTTP {status}）")
        if attempt < 3:
            time.sleep(20 * attempt)
    raise SystemExit(f"同步失败: {name} 三次上传均未落到 Gitee {tag}")


if __name__ == "__main__":
    main()
