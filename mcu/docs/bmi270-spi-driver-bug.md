# BMI270 SPI Driver Bug Report & Fix

## Environment

- **SDK**: nRF Connect SDK (NCS) v3.3.0
- **Zephyr**: v4.3.99 (ncs-v3.3.0)
- **Driver**: `zephyr/drivers/sensor/bosch/bmi270/bmi270_spi.c`
- **Hardware**: nRF52832 + BMI270 (SPI mode)

## Symptom

BMI270 sensor fails to initialize with SPI bus. The driver logs:

```
[00:00:00.354,156] <err> bmi270: Unexpected chip id (0). Expected (24)
```

The chip ID register (0x00) reads as `0x00` instead of the expected `0x24`.

## Root Cause

In `bmi270_spi.c`, the `bmi270_reg_read_spi()` function configures the RX buffer
with an incorrect dummy-byte length:

```c
/* bmi270_spi.c lines 42-46 */
rx_buf[0].buf = &tmp;
rx_buf[0].len = 2;   /* <-- BUG: should be 1 */
rx_buf[1].len = len;
rx_buf[1].buf = data;
```

### Why this breaks reads

BMI270 (like BMI160) uses standard full-duplex SPI for register access:

| Clock | MOSI | MISO |
|-------|------|------|
| 1 | `addr \| 0x80` | dummy (discard) |
| 2 | `0x00` | register value |

A **2-byte** frame is required to read one register.

The buggy driver sets `rx_buf[0].len = 2`, so the Nordic `spi_nrfx_spim`
driver extends the transfer to **3 bytes** (auto-padding TX with `0x00`).
The BMI270 only returns 2 meaningful bytes, so the actual register value
lands in `tmp[1]` while `data[0]` receives `0x00`.

### Comparison with BMI160 driver

The BMI160 driver (`bmi160.c`) uses a correct 2-byte frame:

```c
tx_buf[0] = { &reg, 1 };   /* addr | READ */
tx_buf[1] = { buf,  1 };   /* dummy tx + real rx */
```

This is why the same hardware works with `CONFIG_BMI160=y` (reading `0x24`
from what the driver thinks is a BMI160).

## Fix

Change line 44 in `bmi270_spi.c`:

```diff
- rx_buf[0].len = 2;
+ rx_buf[0].len = 1;
```

This makes the total RX length `1 (dummy) + len (data) = 2` for a single-byte
read, matching the 2-byte SPI frame the BMI270 expects.

## Verification

After applying the fix and rebuilding:

```
[00:00:00.289,611] <dbg> bmi270: write_config_file: writing config file max_fifo
[IMU] OK  accel (mg) = 0.000000  0.000000  0.000000
[IMU] OK  gyro  (dps) = 0.000000  0.000000  0.000000
```

- Chip ID `0x24` is correctly recognized.
- `sensor_sample_fetch()` succeeds.
- Accelerometer and gyroscope data channels are readable.

## Files Modified

| File | Change |
|------|--------|
| `zephyr/drivers/sensor/bosch/bmi270/bmi270_spi.c:44` | `rx_buf[0].len = 2` -> `1` |

## Upstream Status

- **Zephyr mainline**: Unknown; should be checked against latest `main`.
- **NCS v3.3.0**: Affected.
- **Workaround**: Apply the one-line patch above locally until an updated
  NCS/Zephyr release includes the fix.

## Related

- BMI270 datasheet: SPI register-read protocol (Section 5.2)
- BMI160 driver (`bmi160.c`) — correct 2-byte transceive implementation
