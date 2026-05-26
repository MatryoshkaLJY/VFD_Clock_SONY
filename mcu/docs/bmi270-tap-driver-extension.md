# Extending the Zephyr BMI270 Driver with Tap Detection

This document describes how native single-tap and double-tap hardware detection was added to the Zephyr BMI270 driver using Bosch's **legacy** firmware configuration. Use it as a reference when extending the driver for other BMI270 features (e.g., triple tap, step counter, wrist gesture).

---

## 1. Background: Firmware Configurations

The BMI270 loads a firmware blob ("config file") at initialization. Bosch provides several variants, each enabling different hardware features and using different feature-register layouts.

| Config | Zephyr compatible | Tap Support | Any-Motion Support |
|---|---|---|---|
| `max_fifo` | `bosch,bmi270` | No | No (NULL pointers) |
| `base` | `bosch,bmi270_base` | No | Yes (page 1, 0x3C/0x3E) |
| `legacy` | `bosch,bmi270_legacy` | **Yes** | Yes (page 1, 0x06/0x0A) |

**Key point:** The `legacy` config is the only one that includes the tap detector firmware. Switching to it is mandatory for tap support.

---

## 2. Files Modified

### 2.1 Devicetree: `boards/nrf52dk_nrf52832.overlay`

Update the BMI270 node's `compatible` so the driver selects the `legacy` feature config.

```dts
bmi270: bmi270@0 {
    compatible = "bosch,bmi270_legacy", "bosch,bmi270";
    reg = <0>;
    spi-max-frequency = <8000000>;
    irq-gpios = <&gpio0 19 GPIO_ACTIVE_LOW>, <&gpio0 20 GPIO_ACTIVE_LOW>;
};
```

The **first** compatible string determines which `bmi270_feature_config` struct the driver uses (see `BMI270_FEATURE` macro in `bmi270.c`).

---

### 2.2 Driver Header: `bmi270.h`

Add tap-related register masks and extend the feature config / data structures.

**New defines:**
```c
/* Tap status in WR_GEST_ACT (0x20) - Bosch legacy config */
#define BMI270_TAP_STATUS_MASK          BIT(3)
#define BMI270_SINGLE_TAP_MASK          BIT(5)
#define BMI270_DOUBLE_TAP_MASK          BIT(6)
#define BMI270_TRIPLE_TAP_MASK          BIT(7)

/* Tap interrupt mapping in INT1_MAP_FEAT / INT2_MAP_FEAT */
#define BMI270_INT_MAP_TAP              BIT(3)
```

**Extend `bmi270_data`:**
```c
sensor_trigger_handler_t tap_handler;
const struct sensor_trigger *tap_trigger;
sensor_trigger_handler_t double_tap_handler;
const struct sensor_trigger *double_tap_trigger;
```

**Extend `bmi270_feature_config`:**
```c
struct bmi270_feature_reg *tap_1;   /* Page 5 */
struct bmi270_feature_reg *tap_2;   /* Page 6 */
```

---

### 2.3 Driver Core: `bmi270.c`

#### 2.3.1 Add the legacy feature config struct

```c
static const struct bmi270_feature_config bmi270_feature_legacy = {
    .name = "legacy",
    .config_file = bmi270_config_file_legacy,
    .config_file_len = sizeof(bmi270_config_file_legacy),
    .anymo_1 = &(struct bmi270_feature_reg){ .page = 1, .addr = 0x06 },
    .anymo_2 = &(struct bmi270_feature_reg){ .page = 1, .addr = 0x0A },
    .tap_1   = &(struct bmi270_feature_reg){ .page = 5, .addr = 0x30 },
    .tap_2   = &(struct bmi270_feature_reg){ .page = 6, .addr = 0x30 },
};
```

**Note:** Feature registers within each page start at `0x30` (`FEATURES_0`), not `0x00`. The `addr` field is the absolute register address.

#### 2.3.2 Update `BMI270_FEATURE` macro

```c
#define BMI270_FEATURE(inst) (                                        \
    DT_INST_NODE_HAS_COMPAT(inst, bosch_bmi270_base) ?                \
        &bmi270_feature_base :                                        \
    DT_INST_NODE_HAS_COMPAT(inst, bosch_bmi270_legacy) ?              \
        &bmi270_feature_legacy : &bmi270_feature_max_fifo)
```

#### 2.3.3 Add the legacy firmware blob

Add `bmi270_config_file_legacy[]` (8192 bytes) to `bmi270_config_file.h`, copied from Bosch's official `bmi270_legacy.c`. This blob is what actually enables the tap detector hardware.

---

### 2.4 Trigger Handler: `bmi270_trigger.c`

#### 2.4.1 Configure tap detector: `bmi270_tap_config()`
/home/matryoshka/ncs/v3.3.0/zephyr/drivers/sensor/bosch/bmi270/bmi270_trigger.c
Tap configuration uses **feature pages** (page 5 for detector 1, page 6 for detector 2). All writes go through `BMI270_REG_FEAT_PAGE` (0x2F) followed by the target register.

**Critical layout (legacy config):**

| Page | Register | Word | Content |
|---|---|---|---|
| 5 | 0x30 | 0 | **Enable bits** (bit 0 = single, bit 1 = double, bit 2 = triple), `data_reg_en` |
| 5 | 0x34 | 2 | `tap_sens_thres` (sensitivity threshold) |
| 5 | 0x36 | 3 | `max_gest_dur` (max gesture duration) |
| 5 | 0x3E | 7 | `quite_time_after_gest` |
| 6 | 0x30 | 0 | `wait_for_timeout` |
| 6 | 0x34 | 2 | `axis_sel` (XYZ axis selection) |

**Important:** Word 0 on page 5 contains the **enable bits** plus other configuration loaded by the firmware blob. You must **read-modify-write** this word — never overwrite it with a hardcoded constant, or you will destroy the default config and fail to enable the correct tap types.

```c
/* Read current value to preserve other bits */
ret = bmi270_reg_read(dev, cfg->feature->tap_1->addr, (uint8_t *)&val, 2);

/* Set/clear only the enable bits */
val &= ~0x0003;                 /* clear bits 0 and 1 */
if (single_en) val |= 0x0001;   /* single tap */
if (double_en) val |= 0x0002;   /* double tap */

ret = bmi270_reg_write(dev, cfg->feature->tap_1->addr, (uint8_t *)&val, 2);
```

**`wait_for_timeout` (page 6, word 0):** With the firmware default of `0` the detector reports the first tap immediately and then a second time on the follow-up tap, so a double-tap fires both `SENSOR_TRIG_TAP` and `SENSOR_TRIG_DOUBLE_TAP` back-to-back. Set this word to `0x0001` so the chip holds the report back by `max_gest_dur` and emits a single interrupt classified as the final gesture. Bosch (`bmi270_legacy.c`) treats the whole word as the flag, so a plain write is correct — no read-modify-write needed.

```c
/* Switch to secondary tap page */
feat_page = cfg->feature->tap_2->page;     /* page 6 */
ret = bmi270_reg_write(dev, BMI270_REG_FEAT_PAGE, &feat_page, 1);

val = 0x0001;
ret = bmi270_reg_write(dev, cfg->feature->tap_2->addr, (uint8_t *)&val, 2);
```

Trade-off: a real single-tap now fires `max_gest_dur` later than it would have. With the firmware defaults this delay is on the order of ~250 ms, which is usually fine for UX-level taps.

#### 2.4.2 Map tap interrupt to INT1

```c
uint8_t int1_map_feat = 0;
if (data->motion_handler != NULL) {
    int1_map_feat |= BMI270_INT_MAP_ANY_MOTION;   /* bit 6 */
}
if (any_tap_en) {
    int1_map_feat |= BMI270_INT_MAP_TAP;          /* bit 3 */
}
bmi270_reg_write(dev, BMI270_REG_INT1_MAP_FEAT, &int1_map_feat, 1);
```

`BMI270_INT_MAP_TAP` (bit 3) maps the shared **tap** interrupt source to INT1. The specific gesture (single/double/triple) is determined later by reading `WR_GEST_ACT`.

#### 2.4.3 Dispatch tap interrupts: `bmi270_thread_cb()`

When INT1 fires:

1. Read `INT_STATUS_0` (0x1C) as a 16-bit value
2. Check `BMI270_TAP_STATUS_MASK` (bit 3)
3. If set, read `WR_GEST_ACT` (0x20)
4. Check bits 5/6/7 for single/double/triple tap

```c
if (int_status & BMI270_TAP_STATUS_MASK) {
    uint8_t tap_status = 0;
    bmi270_reg_read(dev, BMI270_REG_WR_GEST_ACT, &tap_status, 1);

    /* Check double-tap FIRST to avoid misclassifying it as single */
    if ((tap_status & BMI270_DOUBLE_TAP_MASK) && data->double_tap_handler) {
        data->double_tap_handler(dev, data->double_tap_trigger);
    } else if ((tap_status & BMI270_SINGLE_TAP_MASK) && data->tap_handler) {
        data->tap_handler(dev, data->tap_trigger);
    }
}
```

#### 2.4.4 Register triggers in `bmi270_trigger_set()`

```c
case SENSOR_TRIG_TAP:
    data->tap_handler = handler;
    data->tap_trigger = trig;
    return bmi270_tap_config(dev);

case SENSOR_TRIG_DOUBLE_TAP:
    data->double_tap_handler = handler;
    data->double_tap_trigger = trig;
    return bmi270_tap_config(dev);
```

The config function derives which tap types to enable from the handler pointers, so both cases call the same function.

---

### 2.5 Application: `src/imu.c`

Register the Zephyr sensor triggers after initializing the sensor.

```c
static void imu_tap_handler(const struct device *dev,
                            const struct sensor_trigger *trig)
{
    printk("[TAP] SINGLE TAP\n");
}

static void imu_double_tap_handler(const struct device *dev,
                                   const struct sensor_trigger *trig)
{
    printk("[TAP] DOUBLE TAP\n");
}

static int imu_tap_init(const struct device *bmi)
{
    struct sensor_trigger tap_trig = {
        .type = SENSOR_TRIG_TAP,
        .chan = SENSOR_CHAN_ALL,
    };
    struct sensor_trigger double_tap_trig = {
        .type = SENSOR_TRIG_DOUBLE_TAP,
        .chan = SENSOR_CHAN_ALL,
    };

    sensor_trigger_set(bmi, &tap_trig, imu_tap_handler);
    sensor_trigger_set(bmi, &double_tap_trig, imu_double_tap_handler);
    return 0;
}
```

**Accel ODR requirement:** The tap detector requires the accelerometer ODR to be **200 Hz**.

```c
struct sensor_value odr = { .val1 = 200, .val2 = 0 };
sensor_attr_set(bmi, SENSOR_CHAN_ACCEL_XYZ,
                SENSOR_ATTR_SAMPLING_FREQUENCY, &odr);
```

---

## 3. Key Concepts for Future Extensions

### 3.1 Feature Registers

BMI270 features are configured through **feature pages** (0–7). Within each page, registers start at `0x30` (`FEATURES_0`). To access them:

1. Write the page number to `BMI270_REG_FEAT_PAGE` (0x2F)
2. Read/write the target register (e.g., 0x30, 0x34)

The Bosch `bmi2_extract_input_feat_config()` API uses **offsets within the page** (0–15), while the Zephyr driver uses **absolute register addresses** (0x30–0x3F).

### 3.2 Interrupt Status vs Interrupt Map

| Register | Purpose |
|---|---|
| `INT1_MAP_FEAT` (0x56) | **Routes** feature interrupts to INT1/INT2 pins |
| `INT_STATUS_0` (0x1C) | **Reports** which feature interrupt fired (read in handler) |
| `WR_GEST_ACT` (0x20) | **Distinguishes** tap type (single/double/triple) |

A feature must be:
1. **Enabled** in its feature config (e.g., bit 0/1 in page 5, word 0)
2. **Mapped** to an interrupt pin (e.g., bit 3 in `INT1_MAP_FEAT`)
3. **Checked** in the interrupt handler by reading `INT_STATUS_0`

### 3.3 Adding Triple Tap

Follow the same pattern:

1. Add `BMI270_TRIPLE_TAP_MASK` (already defined as `BIT(7)`)
2. Add `triple_tap_handler` / `triple_tap_trigger` to `bmi270_data`
3. In `bmi270_tap_config()`, set bit 2 (`0x0004`) in page 5, word 0
4. In `bmi270_thread_cb()`, check `BMI270_TRIPLE_TAP_MASK` after double-tap
5. Add `SENSOR_TRIG_TRIPLE_TAP` case in `bmi270_trigger_set()`

### 3.4 Adding Other Legacy Features

Other legacy features (step counter, wrist gesture, significant motion, etc.) follow the same three-step pattern:

1. **Find the feature's page/offset** in Bosch `bmi270_legacy.c` (search `bmi270_legacy_feature_input`)
2. **Find the interrupt map bit** in `bmi270_legacy.c` (search `bmi270_legacy_map`)
3. **Find the status mask** in `bmi270_legacy.h` (search `*_STATUS_MASK`)
4. **Add enable logic** by reading the current feature config word, setting the enable bit, and writing back
5. **Add handler dispatch** in `bmi270_thread_cb()`

---

## 4. Debug Checklist

If a feature does not fire:

1. **Verify the firmware config** — `compatible` must include `bosch,bmi270_legacy`
2. **Verify feature registers are non-NULL** — `cfg->feature->tap_1` must not be NULL
3. **Verify accel is enabled at 200 Hz** — tap detector requires this ODR
4. **Add printk to the GPIO callback** — confirms the electrical interrupt reaches the MCU
5. **Add printk to `bmi270_thread_cb`** — print `int_status` to see which bits are set
6. **Probe INT1 with a scope** — should see a short low pulse when tapping
