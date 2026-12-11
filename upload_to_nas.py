# -*- coding: utf-8 -*-
"""一键把本目录所有文件清空覆盖上传到 NAS 的 /vol2/1000/ISO/zh_OS"""
import os
import stat
import sys
import tarfile
import tempfile
import time

TOOLS = os.path.join(os.path.expanduser("~"), ".zhos_tools")
if os.path.isdir(TOOLS):
    sys.path.insert(0, TOOLS)

try:
    import paramiko
except ImportError:
    print("[错误] 缺少 paramiko，请先运行：")
    print(r'  "C:\Users\ZhangHaoJun\AppData\Local\Programs\Python\Python313\python.exe" -m pip install --target "%USERPROFILE%\.zhos_tools" paramiko')
    input("\n按回车退出...")
    sys.exit(1)

# [N13] 主机/账号/私钥路径不再写死在源码里（这是要推到公共仓库的）。
# 优先级：环境变量 > 同目录 nas.conf > 报错。
# nas.conf 已在 .gitignore 里，格式见 nas.conf.example。
LOCAL_DIR = os.path.dirname(os.path.abspath(__file__))


def _load_conf():
    conf = {}
    conf_path = os.path.join(LOCAL_DIR, "nas.conf")
    try:
        with open(conf_path, "r", encoding="utf-8") as fh:
            for line in fh:
                line = line.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                conf[k.strip().lower()] = v.strip()
    except FileNotFoundError:
        pass
    return conf


_CONF = _load_conf()

HOST = os.environ.get("ZHOS_NAS_HOST") or _CONF.get("host") or ""
PORT = int(os.environ.get("ZHOS_NAS_PORT") or _CONF.get("port") or 22)
USER = os.environ.get("ZHOS_NAS_USER") or _CONF.get("user") or ""
KEY = os.environ.get("ZHOS_NAS_KEY") or _CONF.get("key") or \
    os.path.join(os.path.expanduser("~"), ".ssh", "zhos_nas")
KEY = os.path.expanduser(KEY)      # 配置文件里的 ~ 也要展开
REMOTE_DIR = os.environ.get("ZHOS_NAS_DIR") or _CONF.get("dir") or "/vol2/1000/ISO/zh_OS"

if not HOST or not USER:
    print("[错误] 没有配置 NAS 主机/账号。")
    print("  复制 nas.conf.example 为 nas.conf 并填好，")
    print("  或设置环境变量 ZHOS_NAS_HOST / ZHOS_NAS_USER。")
    input("\n按回车退出...")
    sys.exit(1)


def human(n):
    for unit in ("B", "KB", "MB", "GB"):
        if n < 1024:
            return f"{n:.1f}{unit}"
        n /= 1024
    return f"{n:.1f}TB"


REPARSE = 0x400  # FILE_ATTRIBUTE_REPARSE_POINT
_packed = [0]
# 这些目录一律不上传（WorkBuddy 的工作数据）
SKIP_NAMES = {".workbuddy", "workbuddy", ".workbuddy-key-fallback"}


def _is_special(st):
    return bool(getattr(st, "st_file_attributes", 0) & REPARSE)


def _add_entry(tar, full, arcname):
    """只打包普通文件和目录，跳过符号链接/联接点（Windows 上读不了）"""
    if arcname.rsplit("/", 1)[-1].lower() in SKIP_NAMES:
        return
    st = os.lstat(full)
    if _is_special(st):
        return
    if stat.S_ISDIR(st.st_mode):
        ti = tarfile.TarInfo(arcname)
        ti.type = tarfile.DIRTYPE
        ti.mode = st.st_mode & 0o777
        ti.mtime = int(st.st_mtime)
        tar.addfile(ti)
        for child in os.scandir(full):
            _add_entry(tar, child.path, arcname + "/" + child.name)
    elif stat.S_ISREG(st.st_mode):
        _packed[0] += 1
        if _packed[0] % 500 == 0:
            print(f"\r      已打包 {_packed[0]} 个文件 ...", end="", flush=True)
        ti = tarfile.TarInfo(arcname)
        ti.size = st.st_size
        ti.mode = st.st_mode & 0o777
        ti.mtime = int(st.st_mtime)
        with open(full, "rb") as fh:
            tar.addfile(ti, fh)


def make_archive(path):
    """把 LOCAL_DIR 下所有内容打包成 tar.gz"""
    count = 0
    total = 0
    for root, dirs, files in os.walk(LOCAL_DIR):
        dirs[:] = [d for d in dirs
                   if d.lower() not in SKIP_NAMES and not os.path.islink(os.path.join(root, d))]
        for f in files:
            fp = os.path.join(root, f)
            try:
                st = os.stat(fp, follow_symlinks=False)
            except OSError:
                continue
            if os.path.islink(fp) or _is_special(st):
                continue
            count += 1
            total += st.st_size
    print(f"[1/4] 打包本地文件：{count} 个，约 {human(total)}")
    fd, tar_path = tempfile.mkstemp(suffix=".tar.gz")
    os.close(fd)
    with tarfile.open(tar_path, "w:gz", compresslevel=1) as tar:
        for name in os.listdir(LOCAL_DIR):
            full = os.path.join(LOCAL_DIR, name)
            if full == tar_path:
                continue
            _add_entry(tar, full, name)
    print()
    return tar_path, count


def main():
    if not os.path.isfile(KEY):
        print(f"[错误] 找不到密钥：{KEY}")
        input("\n按回车退出...")
        return 1
    if not os.path.isdir(LOCAL_DIR):
        print(f"[错误] 找不到本地目录：{LOCAL_DIR}")
        input("\n按回车退出...")
        return 1

    started = time.time()
    tar_path, local_count = make_archive(LOCAL_DIR)

    client = paramiko.SSHClient()
    client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    try:
        print(f"[2/4] 连接 NAS {HOST} ...")
        client.connect(HOST, port=PORT, username=USER, key_filename=KEY,
                       timeout=15, auth_timeout=15, banner_timeout=15,
                       allow_agent=False, look_for_keys=False)

        sftp = client.open_sftp()
        remote_tar = "/tmp/zhos_upload.tar.gz"
        size = os.path.getsize(tar_path)
        last = [0]

        def progress(done, total):
            pct = int(done * 100 / total) if total else 100
            if pct >= last[0] + 10 or done == total:
                last[0] = pct
                print(f"      上传 {pct}%  ({human(done)} / {human(total)})", flush=True)

        print(f"      上传压缩包 {human(size)} ...")
        sftp.put(tar_path, remote_tar, callback=progress)
        sftp.close()

        print(f"[3/4] 清空远端 {REMOTE_DIR} 并解压 ...")
        cmd = (
            "set -e; "
            f"mkdir -p '{REMOTE_DIR}'; "
            f"find '{REMOTE_DIR}' -mindepth 1 -maxdepth 1 -exec rm -rf -- {{}} +; "
            f"tar -xzf '{remote_tar}' -C '{REMOTE_DIR}'; "
            f"rm -f '{remote_tar}'; "
            f"find '{REMOTE_DIR}' -type f | wc -l"
        )
        stdin, stdout, stderr = client.exec_command(cmd, timeout=300)
        out = stdout.read().decode("utf-8", "ignore").strip()
        err = stderr.read().decode("utf-8", "ignore").strip()
        rc = stdout.channel.recv_exit_status()
        if rc != 0:
            print(f"[失败] 远端命令返回 {rc}\n{err}")
            input("\n按回车退出...")
            return 1
        remote_count = int(out.splitlines()[-1]) if out else 0

        print("[4/4] 完成")
        print(f"      本地文件 {local_count} 个  →  远端文件 {remote_count} 个")
        print(f"      耗时 {time.time() - started:.1f} 秒")
        print(f"      位置：{REMOTE_DIR}")
        return 0
    except Exception as e:
        print(f"[失败] {type(e).__name__}: {e}")
        return 1
    finally:
        client.close()
        try:
            os.remove(tar_path)
        except OSError:
            pass


if __name__ == "__main__":
    code = main()
    print()
    input("按回车关闭窗口...")
    sys.exit(code)
