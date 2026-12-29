"""长时间任务共用的进度输出、取消、子进程和错误说明。准备系统文件的几个脚本用它。

默认输出给命令行里的人看。as_json 时标准输出每行一个 JSON 对象，由 IPA Studio 读取：

    {"event":"step","step":2,"steps":9,"name":"download","text":"从苹果官网下载固件","done":0,"total":8134184261}
    {"event":"progress","done":1048576,"total":8134184261}
    {"event":"note","text":"网络断了，10 秒后接着下载"}
    {"event":"done","text":"系统文件准备好了"}
    {"event":"cancelled","text":"已停止……"}
    {"event":"error","code":"NO_SPACE","text":"……","detail":"原始错误"}

done 和 total 是这一步的真实字节数。total 为 null 表示拿不到总量，界面只能显示已用时间。
进程没有发 done 就退出，一律算没有完成。
"""
from __future__ import annotations

import ctypes
import errno
import json
import os
import subprocess
import sys
import threading
import time
from ctypes import wintypes

INTERVAL = 0.2  # 每秒最多报 5 次进度
EXIT_CANCELLED = 3


class Cancelled(Exception):
    pass


class Failure(Exception):
    """能认出原因的失败。code 固定不变，界面按它给按钮；text 可以直接给用户看。"""

    def __init__(self, code: str, text: str, detail: object = "", **values):
        super().__init__(text)
        self.code, self.text, self.detail, self.values = code, text, str(detail), values


def explain(error: BaseException) -> Failure:
    if isinstance(error, Failure):
        return error
    if isinstance(error, OSError):
        windows = getattr(error, "winerror", None)
        if error.errno == errno.ENOSPC or windows in (39, 112):
            return Failure("DISK_FULL", "磁盘空间已满，请先腾出空间后重试。", error)
        if windows in (5, 32, 33):
            return Failure("FILE_IN_USE", "有文件被其他程序占用，或没有写入权限（安全软件也可能拦截）。"
                                          "请稍后再试；仍然不行，请检查文件夹权限。", error)
    return Failure("INTERNAL", "准备没有完成。请再试一次；还是不行的话，复制检查结果发给开发者，"
                               "地址在“先看这里.txt”里。", f"{type(error).__name__}: {error}")


def patiently(action, *arguments, seconds: float = 30):
    """杀毒软件扫描刚写出的文件时会短暂占用它，隔一会儿再试，不为这个重做前面的工作。"""
    begin, delay = time.monotonic(), 0.2
    while True:
        try:
            return action(*arguments)
        except OSError as error:
            if getattr(error, "winerror", None) not in (5, 32, 33) or time.monotonic() - begin > seconds:
                raise
        time.sleep(delay)
        delay = min(delay * 2, 5)


def kill_with_parent_job():
    """放进这个作业对象的子进程，在本进程以任何方式结束时一起结束，不会残留着占用文件。"""
    class Basic(ctypes.Structure):
        _fields_ = [("a", ctypes.c_int64 * 2), ("LimitFlags", wintypes.DWORD), ("b", ctypes.c_size_t * 2),
                    ("c", wintypes.DWORD), ("d", ctypes.c_size_t), ("e", wintypes.DWORD * 2)]

    class Extended(ctypes.Structure):
        _fields_ = [("basic", Basic), ("io", ctypes.c_uint64 * 6), ("memory", ctypes.c_size_t * 4)]
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateJobObjectW.restype = wintypes.HANDLE
    kernel.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    kernel.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    job, limits = kernel.CreateJobObjectW(None, None), Extended()
    limits.basic.LimitFlags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    if not job or not kernel.SetInformationJobObject(job, 9, ctypes.byref(limits), ctypes.sizeof(limits)):
        raise ctypes.WinError(ctypes.get_last_error())

    def adopt(child: subprocess.Popen) -> None:
        if not kernel.AssignProcessToJobObject(job, int(child._handle)) and child.poll() is None:
            raise ctypes.WinError(ctypes.get_last_error())
    return adopt


class Task:
    def __init__(self, steps: int = 0, as_json: bool = False):
        self.steps, self.as_json, self.number = steps, as_json, 0
        self.stop = threading.Event()
        self.guard = threading.Lock()
        self.children: set[subprocess.Popen] = set()
        self.adopt = kill_with_parent_job()
        self.done, self.total, self.shown, self.first, self.begin = 0, None, 0.0, 0, 0.0

    # 输出 ------------------------------------------------------------
    def emit(self, event: str, **fields) -> None:
        if self.as_json:
            line = json.dumps({"event": event, **fields}, ensure_ascii=False)
        elif event == "step":
            line = f"第 {fields['step']} 步，共 {fields['steps']} 步：{fields['text']}"
        elif event == "progress":
            sys.stdout.write("\r  " + self.summary() + "   ")
            sys.stdout.flush()
            return
        else:
            line = "\n" + fields["text"] + (f"\n详细信息：{fields['detail']}" if fields.get("detail") else "")
        try:
            sys.stdout.write(line + "\n")
            sys.stdout.flush()
        except OSError:  # 界面已经不在了
            self.cancel()

    def summary(self) -> str:
        if not self.total:
            return f"{self.done / 2**20:.0f} MB"
        speed = (self.done - self.first) / max(time.monotonic() - self.begin, 0.001)
        left = (self.total - self.done) / max(speed, 1)
        return f"{self.done / self.total:6.1%}  {speed / 2**20:5.0f} MB/秒  剩余约 {left / 60:.0f} 分钟"

    def step(self, name: str, text: str, total: int | None = None, done: int = 0) -> None:
        self.check()
        if self.number and not self.as_json:
            print()
        self.number += 1
        self.done, self.first, self.total = done, done, total
        self.begin = self.shown = time.monotonic()
        self.emit("step", step=self.number, steps=self.steps, name=name, text=text, done=done, total=total)

    def expect(self, total: int) -> None:
        """这一步开始以后才知道总量，例如要先读出镜像清单。"""
        self.total = total
        self.emit("progress", done=self.done, total=total)

    def advance(self, count: int) -> None:
        self.check()
        self.done += count
        now = time.monotonic()
        if now - self.shown >= INTERVAL or self.done == self.total:
            self.shown = now
            self.emit("progress", done=self.done, total=self.total)

    def note(self, text: str) -> None:
        self.emit("note", text=text)

    # 取消 ------------------------------------------------------------
    def check(self) -> None:
        if self.stop.is_set():
            raise Cancelled

    def wait(self, seconds: float) -> None:
        self.stop.wait(seconds)
        self.check()

    def cancel(self) -> None:
        with self.guard:
            self.stop.set()
            for child in self.children:
                child.kill()

    def cancel_on_stdin_eof(self) -> None:
        """界面用关闭标准输入来取消：窗口程序没有控制台，发不了 Ctrl+C；界面自己崩溃时管道也会断开。"""
        def watch():
            try:
                while os.read(0, 1):  # 不能用 sys.stdin，它的缓冲锁会让解释器退出时出错
                    pass
            except OSError:
                pass
            self.cancel()
        threading.Thread(target=watch, daemon=True).start()

    # 子进程 ----------------------------------------------------------
    def start(self, command, **options) -> subprocess.Popen:
        self.check()
        child = subprocess.Popen([str(part) for part in command], stdin=subprocess.DEVNULL,
                                 creationflags=subprocess.CREATE_NO_WINDOW, **options)
        self.adopt(child)
        with self.guard:
            self.children.add(child)
            if self.stop.is_set():
                child.kill()
        return child

    def forget(self, child: subprocess.Popen) -> None:
        """无论成功还是出错都要调用：没结束就结束它，这样才能删掉它打开着的文件。"""
        if child.poll() is None:
            child.kill()
        child.wait()
        for pipe in (child.stdout, child.stderr):
            if pipe:
                pipe.close()
        with self.guard:
            self.children.discard(child)

    def run(self, command) -> tuple[int, bytes, bytes]:
        child = self.start(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            output, errors = child.communicate()
        finally:
            self.forget(child)
        self.check()
        return child.returncode, output, errors
