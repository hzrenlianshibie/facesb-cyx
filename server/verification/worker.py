"""Test-only child process. A parent-owned pipe stops the normal CLI gracefully."""
import _thread
import json
import os
import sys
import threading
from pathlib import Path
from attendance_server.__main__ import main


def peak_rss_bytes():
    if os.name == "nt":
        import ctypes
        from ctypes import wintypes
        class Counters(ctypes.Structure):
            _fields_ = [("cb",wintypes.DWORD),("faults",wintypes.DWORD)] + [
                (k,ctypes.c_size_t) for k in ("peak","current","pp","p","np","n","pf","ppf")]
        data = Counters()
        data.cb = ctypes.sizeof(data)
        current = ctypes.windll.kernel32.GetCurrentProcess
        current.restype = wintypes.HANDLE
        get_memory = ctypes.windll.psapi.GetProcessMemoryInfo
        get_memory.argtypes = (wintypes.HANDLE, ctypes.POINTER(Counters), wintypes.DWORD)
        if not get_memory(current(), ctypes.byref(data), data.cb):
            raise ctypes.WinError()
        return data.peak
    import resource
    size = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    return size if sys.platform == "darwin" else size*1024


def stop_on_input():
    sys.stdin.buffer.readline()
    _thread.interrupt_main()


if __name__=="__main__":
    threading.Thread(target=stop_on_input,daemon=True).start()
    try:
        main()
    except KeyboardInterrupt:
        pass
    finally:
        cpu=os.times()
        Path(os.environ["ATTENDANCE_DATA_DIR"],"resources.json").write_text(json.dumps({
            "server_cpu_seconds":round(cpu.user+cpu.system,3),"server_peak_rss_bytes":peak_rss_bytes()}))
