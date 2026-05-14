# linux-adc-chardev

A Linux **character device driver** that exposes an ADC interface via `/dev/adc0`.

Simulates a DMA-driven ADC (like STM32 ADC + DMA controller) entirely in the kernel,
demonstrating the full Linux char-device stack: `cdev`, `kfifo`, `sysfs`, `debugfs`,
`ioctl`, `poll`, interrupt-safe spinlocks, and wait queues.

---

## Features

| Feature | Implementation |
|---------|---------------|
| `/dev/adc0` char device | `cdev`, `alloc_chrdev_region` |
| Ring buffer | `DECLARE_KFIFO_PTR` (lock-free fast path) |
| Blocking + non-blocking `read()` | `wait_queue_head_t`, `O_NONBLOCK` |
| `poll()` / `select()` / `epoll` support | `poll_table` |
| Runtime config via `ioctl()` | `ADC_IOCTL_GET/SET_CONFIG`, `FLUSH` |
| sysfs attributes | `sample_rate`, `resolution`, `channel`, counters |
| debugfs | `stats`, `registers` (simulated STM32 ADC register dump) |
| Sample generator | Kernel timer firing at `sample_rate` Hz, sine wave + noise |

---

## Directory layout

```
linux-adc-chardev/
├── src/adc_chardev.c      # kernel module (~430 lines)
├── include/adc_chardev.h  # shared UAPI (ioctl numbers, adc_config struct)
├── test/adc_test.py       # userspace test suite + live oscilloscope plot
├── Makefile
└── README.md
```

---

## Build & load

```bash
# Prerequisites (Raspberry Pi OS / Ubuntu)
sudo apt install linux-headers-$(uname -r) build-essential

# Build
git clone https://github.com/<you>/linux-adc-chardev.git
cd linux-adc-chardev
make

# Load
sudo insmod adc_chardev.ko
dmesg | grep adc_chardev
# adc_chardev: /dev/adc0 registered (major=240, rate=1000Hz, res=12bit)
```

---

## Usage

### sysfs

```bash
BASE=/sys/class/adc_dev/adc0

# Read config
cat $BASE/sample_rate        # 1000
cat $BASE/resolution         # 12
cat $BASE/channel            # 0

# Change sample rate to 500 Hz
echo 500 > $BASE/sample_rate

# Stats
cat $BASE/sample_count
cat $BASE/overflow_count
```

### debugfs

```bash
sudo mount -t debugfs none /sys/kernel/debug   # if not already mounted

cat /sys/kernel/debug/adc_chardev/stats
cat /sys/kernel/debug/adc_chardev/registers
```

### Direct read (bash)

```bash
# Read 20 raw bytes (10 u16 samples) with xxd
sudo dd if=/dev/adc0 bs=20 count=1 2>/dev/null | xxd
```

### Python test suite

```bash
sudo python3 test/adc_test.py               # all tests
sudo python3 test/adc_test.py --stream 200  # stream 200 samples
sudo python3 test/adc_test.py --plot        # live oscilloscope (needs matplotlib)
```

---

## How it works

```
Kernel timer (fires at sample_rate Hz)
        │
        ▼
 adc_timer_callback()          ← simulates DMA IRQ from STM32 ADC
   synthesize u16 sample       ← sine_lut[phase] + random noise, scaled to resolution
        │
        ▼
   kfifo_put(&sample_fifo)     ← lock-free ring buffer (spinlock IRQ-safe)
   wake_up_interruptible()     ← unblock any sleeping read()
        │
        ▼
   adc_read()                  ← kfifo_to_user() → user buffer
   adc_poll()                  ← POLLIN when fifo non-empty
   adc_ioctl()                 ← GET/SET config, FLUSH
```

### Key kernel APIs used

- `DECLARE_KFIFO_PTR` / `kfifo_to_user` — zero-copy FIFO drain to userspace
- `timer_setup` / `mod_timer` — periodic sample generation
- `spin_lock_irqsave` — interrupt-safe critical sections
- `wait_event_interruptible` / `wake_up_interruptible` — blocking read
- `sysfs_emit` / `DEVICE_ATTR_RW` — sysfs attribute boilerplate
- `debugfs_create_file` / `DEFINE_SHOW_ATTRIBUTE` — debugfs entries
- `_IOR` / `_IOW` — ioctl number encoding

---

## Unload

```bash
sudo rmmod adc_chardev
```

---

## References

- [Linux kernel char device guide](https://www.kernel.org/doc/html/latest/driver-api/misc_devices.html)
- [kfifo API](https://www.kernel.org/doc/html/latest/core-api/kernel-api.html#fifo-buffer)
- [debugfs usage](https://www.kernel.org/doc/html/latest/filesystems/debugfs.html)
- [ioctl-number.rst](https://www.kernel.org/doc/html/latest/userspace-api/ioctl/ioctl-number.html)
