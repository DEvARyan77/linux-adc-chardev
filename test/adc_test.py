"""
adc_test.py — Userspace test client for adc_chardev kernel module

Tests:
  1. Single blocking read
  2. Non-blocking read (EAGAIN check)
  3. ioctl GET/SET config round-trip
  4. FLUSH ioctl
  5. Concurrent reader stress test
  6. Live oscilloscope plot (--plot flag)

Usage:
    sudo python3 test/adc_test.py               # run all tests
    sudo python3 test/adc_test.py --plot        # live plot
    sudo python3 test/adc_test.py --stream 1000 # stream N samples

Author: Dev Aryan <devaryan7766@gmail.com>
SPDX-License-Identifier: GPL-2.0-only
"""

import argparse
import array
import ctypes
import fcntl
import os
import struct
import sys
import threading
import time

DEVICE = "/dev/adc0"

ADC_IOC_MAGIC     = ord('A')
# _IOR(magic, nr, size)  →  direction=2(read), size in bits 16..29
# _IOW(magic, nr, size)  →  direction=1(write)
# struct adc_config = 3 × uint32 = 12 bytes

def _IOR(magic, nr, size): return (2 << 30) | (size << 16) | (magic << 8) | nr
def _IOW(magic, nr, size): return (1 << 30) | (size << 16) | (magic << 8) | nr
def _IO(magic, nr):        return (magic << 8) | nr

CONFIG_SIZE          = 12   # 3 × uint32
ADC_IOCTL_GET_CONFIG = _IOR(ADC_IOC_MAGIC, 1, CONFIG_SIZE)
ADC_IOCTL_SET_CONFIG = _IOW(ADC_IOC_MAGIC, 2, CONFIG_SIZE)
ADC_IOCTL_FLUSH      = _IO(ADC_IOC_MAGIC,  3)

CONFIG_FMT = "III"   # sample_rate, resolution, channel


def open_device(flags=os.O_RDWR):
    if os.geteuid() != 0:
        print("Warning: may need root. Try: sudo python3 adc_test.py")
    return os.open(DEVICE, flags)


def get_config(fd):
    buf = bytearray(CONFIG_SIZE)
    fcntl.ioctl(fd, ADC_IOCTL_GET_CONFIG, buf)
    rate, res, ch = struct.unpack(CONFIG_FMT, buf)
    return {"sample_rate": rate, "resolution": res, "channel": ch}


def set_config(fd, sample_rate, resolution, channel):
    buf = struct.pack(CONFIG_FMT, sample_rate, resolution, channel)
    fcntl.ioctl(fd, ADC_IOCTL_SET_CONFIG, bytearray(buf))


def flush(fd):
    fcntl.ioctl(fd, ADC_IOCTL_FLUSH)


def read_samples(fd, n_samples):
    """Read exactly n_samples u16 values (blocking)."""
    byte_count = n_samples * 2
    data = b""
    while len(data) < byte_count:
        chunk = os.read(fd, byte_count - len(data))
        if not chunk:
            break
        data += chunk
    arr = array.array('H')
    arr.frombytes(data)
    return list(arr)


PASS = "\033[32mPASS\033[0m"
FAIL = "\033[31mFAIL\033[0m"

def test_blocking_read():
    print("\n[1] Blocking read — 10 samples")
    fd = open_device()
    try:
        samples = read_samples(fd, 10)
        assert len(samples) == 10, f"Expected 10, got {len(samples)}"
        print(f"    Samples: {samples[:5]}… ({PASS})")
    except Exception as e:
        print(f"    {FAIL}: {e}")
    finally:
        os.close(fd)


def test_nonblocking():
    print("\n[2] Non-blocking read after FLUSH")
    fd = open_device(os.O_RDWR | os.O_NONBLOCK)
    try:
        flush(fd)
        time.sleep(0.001)   # let timer run once
        data = os.read(fd, 20)
        print(f"    Got {len(data)//2} sample(s) ({PASS})")
    except BlockingIOError:
        print(f"    Got EAGAIN as expected ({PASS})")
    except Exception as e:
        print(f"    {FAIL}: {e}")
    finally:
        os.close(fd)


def test_ioctl_config():
    print("\n[3] ioctl GET/SET config round-trip")
    fd = open_device()
    try:
        orig = get_config(fd)
        print(f"    Original: {orig}")

        set_config(fd, sample_rate=500, resolution=10, channel=3)
        new = get_config(fd)
        assert new["sample_rate"] == 500,  f"rate mismatch: {new}"
        assert new["resolution"]  == 10,   f"res mismatch: {new}"
        assert new["channel"]     == 3,    f"ch mismatch: {new}"
        print(f"    New:      {new} ({PASS})")

        set_config(fd, **orig)
    except Exception as e:
        print(f"    {FAIL}: {e}")
    finally:
        os.close(fd)


def test_invalid_ioctl():
    print("\n[4] ioctl validation — bad resolution should fail")
    fd = open_device()
    try:
        set_config(fd, sample_rate=1000, resolution=11, channel=0)  # 11 is invalid
        print(f"    {FAIL}: Expected EINVAL, got success")
    except OSError as e:
        import errno
        if e.errno == errno.EINVAL:
            print(f"    Got EINVAL as expected ({PASS})")
        else:
            print(f"    {FAIL}: wrong errno {e.errno}")
    finally:
        os.close(fd)


def test_concurrent_readers():
    print("\n[5] Concurrent reader stress test (3 threads × 100 samples)")
    results = {}
    errors  = {}

    def reader(tid):
        fd = open_device()
        try:
            samples = read_samples(fd, 100)
            results[tid] = len(samples)
        except Exception as e:
            errors[tid] = str(e)
        finally:
            os.close(fd)

    threads = [threading.Thread(target=reader, args=(i,)) for i in range(3)]
    for t in threads: t.start()
    for t in threads: t.join(timeout=10)

    if errors:
        print(f"    {FAIL}: errors: {errors}")
    else:
        print(f"    Thread results: {results} ({PASS})")


def test_sysfs():
    print("\n[6] sysfs attributes")
    base = "/sys/class/adc_dev/adc0"
    attrs = ["sample_rate", "resolution", "channel", "sample_count", "overflow_count"]
    for a in attrs:
        path = f"{base}/{a}"
        try:
            val = open(path).read().strip()
            print(f"    {a:20s} = {val}")
        except FileNotFoundError:
            print(f"    {a:20s} : NOT FOUND (module not loaded?)")


def test_debugfs():
    print("\n[7] debugfs")
    for fname in ["stats", "registers"]:
        path = f"/sys/kernel/debug/adc_chardev/{fname}"
        try:
            print(f"\n  --- {fname} ---")
            print(open(path).read().strip())
        except FileNotFoundError:
            print(f"  {path} not found (debugfs not mounted?)")
            print("  Mount with: sudo mount -t debugfs none /sys/kernel/debug")


def stream(n_samples):
    print(f"Streaming {n_samples} samples from {DEVICE}…\n")
    fd = open_device()
    try:
        cfg = get_config(fd)
        vref = 3300   # mV
        full_scale = (1 << cfg["resolution"]) - 1
        samples = read_samples(fd, n_samples)
        for i, s in enumerate(samples):
            v = s / full_scale * vref
            bar = "█" * int(v / vref * 30)
            print(f"[{i:5d}] {s:5d}  {v:7.1f} mV  {bar}")
    finally:
        os.close(fd)


def live_plot():
    try:
        import matplotlib.pyplot as plt
        import collections
    except ImportError:
        print("pip install matplotlib")
        sys.exit(1)

    fd   = open_device(os.O_RDWR | os.O_NONBLOCK)
    buf  = collections.deque(maxlen=256)

    plt.ion()
    fig, (ax1, ax2) = plt.subplots(2, 1, figsize=(11, 6))
    fig.suptitle("ADC CharDev — Live Oscilloscope", fontsize=12)

    ax1.set_title("Waveform"); ax1.set_ylabel("ADC counts"); ax1.grid(True, alpha=0.4)
    ax2.set_title("Histogram"); ax2.set_xlabel("ADC value"); ax2.set_ylabel("Frequency")

    line, = ax1.plot([], [], color="dodgerblue", linewidth=1)

    print("Live plot running (close window to stop)…")
    try:
        while plt.fignum_exists(fig.number):
            try:
                raw = os.read(fd, 64)
                arr = array.array('H')
                arr.frombytes(raw[:len(raw)-(len(raw)%2)])
                buf.extend(arr)
            except BlockingIOError:
                pass

            if buf:
                xs = list(range(len(buf)))
                ys = list(buf)
                line.set_data(xs, ys)
                ax1.set_xlim(0, len(buf))
                ax1.set_ylim(0, max(ys) * 1.1 or 4096)
                ax2.cla()
                ax2.hist(ys, bins=64, color="steelblue", edgecolor="white", linewidth=0.4)
                ax2.set_title("Histogram"); ax2.set_xlabel("ADC value"); ax2.set_ylabel("Frequency")
                fig.canvas.draw(); fig.canvas.flush_events()
            time.sleep(0.05)
    except KeyboardInterrupt:
        pass
    finally:
        os.close(fd)
    plt.ioff(); plt.show()


def main():
    parser = argparse.ArgumentParser(description="adc_chardev userspace test")
    parser.add_argument("--plot",   action="store_true", help="Live oscilloscope plot")
    parser.add_argument("--stream", type=int, metavar="N", help="Stream N samples")
    args = parser.parse_args()

    if not os.path.exists(DEVICE):
        print(f"Device {DEVICE} not found. Is adc_chardev.ko loaded?")
        print("  sudo insmod adc_chardev.ko")
        sys.exit(1)

    if args.plot:
        live_plot()
    elif args.stream:
        stream(args.stream)
    else:
        test_blocking_read()
        test_nonblocking()
        test_ioctl_config()
        test_invalid_ioctl()
        test_concurrent_readers()
        test_sysfs()
        test_debugfs()
        print("\nAll tests done.\n")


if __name__ == "__main__":
    main()
