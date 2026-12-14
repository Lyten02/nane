"""Stage a playtest and run native runtime MCP on its own Windows desktop."""
import ctypes
from ctypes import wintypes as w
import json
import msvcrt
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import uuid


class Startup(ctypes.Structure):
    _fields_ = [("cb", w.DWORD), ("reserved", w.LPWSTR), ("desktop", w.LPWSTR), ("title", w.LPWSTR),
                ("x", w.DWORD), ("y", w.DWORD), ("width", w.DWORD), ("height", w.DWORD),
                ("xchars", w.DWORD), ("ychars", w.DWORD), ("fill", w.DWORD), ("flags", w.DWORD),
                ("show", w.WORD), ("reserved_size", w.WORD), ("reserved_data", w.LPVOID),
                ("stdin", w.HANDLE), ("stdout", w.HANDLE), ("stderr", w.HANDLE)]


class ProcessInfo(ctypes.Structure):
    _fields_ = [("process", w.HANDLE), ("thread", w.HANDLE), ("pid", w.DWORD), ("tid", w.DWORD)]


class BasicLimits(ctypes.Structure):
    _fields_ = [("process_time", ctypes.c_int64), ("job_time", ctypes.c_int64), ("flags", w.DWORD),
                ("min_ws", ctypes.c_size_t), ("max_ws", ctypes.c_size_t), ("active", w.DWORD),
                ("affinity", ctypes.c_size_t), ("priority", w.DWORD), ("scheduling", w.DWORD)]


class JobLimits(ctypes.Structure):
    _fields_ = [("basic", BasicLimits), ("io", ctypes.c_uint64 * 6), ("memory", ctypes.c_size_t * 4)]


def api(dll, name, returns, *args):
    f = getattr(dll, name)
    f.restype, f.argtypes = returns, args
    return f


def checked(value):
    if not value:
        raise ctypes.WinError(ctypes.get_last_error())
    return value


def run_private(argv, cwd):
    user = ctypes.WinDLL("user32", use_last_error=True)
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    close = api(kernel, "CloseHandle", w.BOOL, w.HANDLE)
    new_desktop = api(user, "CreateDesktopW", w.HANDLE, w.LPCWSTR, w.LPCWSTR, w.LPVOID, w.DWORD, w.DWORD, w.LPVOID)
    close_desktop = api(user, "CloseDesktop", w.BOOL, w.HANDLE)
    create = api(kernel, "CreateProcessW", w.BOOL, w.LPCWSTR, w.LPWSTR, w.LPVOID, w.LPVOID,
                 w.BOOL, w.DWORD, w.LPVOID, w.LPCWSTR, ctypes.POINTER(Startup), ctypes.POINTER(ProcessInfo))
    new_job = api(kernel, "CreateJobObjectW", w.HANDLE, w.LPVOID, w.LPCWSTR)
    set_job = api(kernel, "SetInformationJobObject", w.BOOL, w.HANDLE, ctypes.c_int, w.LPVOID, w.DWORD)
    assign = api(kernel, "AssignProcessToJobObject", w.BOOL, w.HANDLE, w.HANDLE)
    resume = api(kernel, "ResumeThread", w.DWORD, w.HANDLE)
    wait = api(kernel, "WaitForSingleObject", w.DWORD, w.HANDLE, w.DWORD)
    kill = api(kernel, "TerminateProcess", w.BOOL, w.HANDLE, w.UINT)
    get_exit = api(kernel, "GetExitCodeProcess", w.BOOL, w.HANDLE, ctypes.POINTER(w.DWORD))
    label = "NanePlaytest-" + uuid.uuid4().hex
    desktop = checked(new_desktop(label, None, None, 0, 0x000F01FF, None))
    job, fds, proc = None, [], ProcessInfo()
    try:
        job = checked(new_job(None, None))
        limits = JobLimits()
        limits.basic.flags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
        checked(set_job(job, 9, ctypes.byref(limits), ctypes.sizeof(limits)))
        for stream in (sys.stdin, sys.stdout, sys.stderr):
            fd = os.dup(stream.fileno())
            fds.append(fd)
            os.set_inheritable(fd, True)
        start = Startup()
        start.cb, start.desktop, start.flags = ctypes.sizeof(start), label, 0x100
        start.stdin, start.stdout, start.stderr = [msvcrt.get_osfhandle(fd) for fd in fds]
        command = ctypes.create_unicode_buffer(subprocess.list2cmdline([str(s) for s in argv]))
        checked(create(str(argv[0]), command, None, None, True, 0x08000004, None, str(cwd),
                       ctypes.byref(start), ctypes.byref(proc)))
        checked(assign(job, proc.process))
        if resume(proc.thread) == 0xFFFFFFFF:
            raise ctypes.WinError(ctypes.get_last_error())
        if wait(proc.process, 0xFFFFFFFF) != 0:
            raise ctypes.WinError(ctypes.get_last_error())
        code = w.DWORD()
        checked(get_exit(proc.process, ctypes.byref(code)))
        return code.value
    finally:
        if proc.process and wait(proc.process, 0) != 0:
            kill(proc.process, 1)
            wait(proc.process, 5000)
        for handle in (proc.thread, proc.process, job):
            if handle:
                close(handle)
        for fd in fds:
            os.close(fd)
        close_desktop(desktop)


def playtest(participant):
    snapshot = participant.tool("snapshot", {})
    assets = Path(snapshot["asset_root"]).resolve()
    runtime = Path(snapshot["editor_bin"]) / "nane.exe"
    source = assets.parent / "project.naneproject.json"
    with tempfile.TemporaryDirectory(prefix="nane-agent-play-") as directory:
        stage = Path(directory)
        # Obtain a private copy before a long asset transfer can outlive the lease.
        scene = stage / "agent-scene.json"
        shutil.copyfile(snapshot["scene"], scene)
        participant.close()
        manifest = json.loads(source.read_text(encoding="utf-8-sig")) if source.exists() else {
            "format": "nane_project", "version": 1, "name": "Agent playtest"}
        shutil.copytree(assets, stage / "assets")
        # Use a unique name so the snapshot cannot replace another referenced scene.
        entry = "scenes/agent-" + uuid.uuid4().hex + ".json"
        target = stage / "assets" / entry
        target.parent.mkdir(exist_ok=True)
        scene.replace(target)
        manifest["startup_scene"] = entry
        if manifest.get("game_module"):
            module = Path(snapshot["game_module"])
            output = (stage / manifest["game_module"]).resolve()
            if not module.is_file() or not output.is_relative_to(stage):
                raise ValueError("Playtest game module is unavailable")
            output.parent.mkdir(parents=True, exist_ok=True)
            for dll in module.parent.glob("*.dll"):
                shutil.copy2(dll, output.parent / dll.name)
            if output.name != module.name:
                shutil.copy2(module, output)
        # A playtest must honor disabled engine services without staging
        # unreviewed project DLLs. Keep shadowed IDs out of the defaults too.
        lock = source.parent / "nane.plugins.json"
        if source.exists() and lock.is_file():
            selection = json.loads(lock.read_text(encoding="utf-8-sig"))
            pins = selection["packages"]
            standard = selection.get("standard", {"*": False} if pins else {})
            standard.update({key: False for key in pins})
            (stage / lock.name).write_text(json.dumps(
                {"format": 1, "packages": {}, "standard": standard}), encoding="utf-8")
        (stage / "project.naneproject.json").write_text(json.dumps(manifest), encoding="utf-8")
        code = run_private([runtime, "--project", stage, "--mcp-stdio", "--no-audio"], stage)
        if code:
            raise RuntimeError(f"Playtest exited with code {code}")
