#include "bsp/board_api.h"
#include "hardware/gpio.h"
#include "hardware/watchdog.h"
#include "pico/bootrom.h"
#include "tusb.h"

#include <string.h>

#include "config.h"
#include "persist.h"
#include "usb_hid.h"

// Quadrature state transition table.
// Index: (prev_AB << 2) | curr_AB
// Values: 0 = invalid/no change, 1 = CW, -1 = CCW
// clang-format off
static const int8_t encoder_table[16] = {
  0,  -1, 1,   0,
  1,  0,  0,   -1,
  -1, 0,  0,  1,
  0, 1, -1, 0,
};
// clang-format on

// A key event with a modifier on a consumer-control key needs four reports
// in sequence (modifier down, key down, key up, modifier up) because the
// Consumer Control HID report has no modifier byte of its own: the modifier
// is sent as a separate keyboard report that brackets the consumer-control
// one, emulating a physical keyboard's media key held with a modifier. Only
// one USB transfer can be in flight on the endpoint at a time, so these are
// sent one per tud_hid_report_complete_cb invocation rather than back to
// back.
typedef enum {
  SEQ_NONE,
  SEQ_SIMPLE_PRESS,     // a plain single-report press; next: its release
  SEQ_MOD_PRESS_SENT,   // modifier-only report sent; next: the consumer key press
  SEQ_KEY_PRESS_SENT,   // consumer key press sent; next: its release
  SEQ_KEY_RELEASE_SENT, // consumer key release sent; next: the modifier release
} seq_state_t;

static config_t config;
static uint8_t encoder_prev_state;
static int32_t encoder_accum;
static seq_state_t seq_state;
static uint16_t seq_code;

static uint8_t read_encoder_state(void) {
  uint8_t a = gpio_get(ENCODER_PIN_A) ? 1 : 0;
  uint8_t b = gpio_get(ENCODER_PIN_B) ? 1 : 0;
  return (a << 1) | b;
}

// Initialize the Pico GPIO pins that are connected to the encoder.
static void encoder_init(void) {
  gpio_init(ENCODER_PIN_A);
  gpio_set_dir(ENCODER_PIN_A, GPIO_IN);
  gpio_pull_up(ENCODER_PIN_A);

  gpio_init(ENCODER_PIN_B);
  gpio_set_dir(ENCODER_PIN_B, GPIO_IN);
  gpio_pull_up(ENCODER_PIN_B);

  encoder_prev_state = read_encoder_state();
  encoder_accum = 0;
}

// Send an HID key event. @type determins if we send a keyboard event
// or a consumer control event.
static bool send_key(uint8_t type, uint16_t code, uint8_t modifier) {
  if (!tud_hid_ready() || seq_state != SEQ_NONE)
    return false;

  if (type == KEY_TYPE_KEYBOARD) {
    uint8_t report[8] = {0};
    report[0] = modifier;
    report[2] = (uint8_t)code;
    tud_hid_report(REPORT_ID_KEYBOARD, report, sizeof(report));
    seq_state = SEQ_SIMPLE_PRESS;
  } else if (modifier != 0) {
    // Emulate a physical keyboard's media key: hold the modifier on the
    // keyboard collection while the consumer control usage is active, so
    // the host's "fine step with modifier held" behavior (e.g. GNOME's
    // finer volume adjustment with Shift) triggers without any host-side
    // customization. The consumer-control report itself follows once this
    // one's completion callback fires.
    uint8_t report[8] = {0};
    report[0] = modifier;
    tud_hid_report(REPORT_ID_KEYBOARD, report, sizeof(report));
    seq_code = code;
    seq_state = SEQ_MOD_PRESS_SENT;
  } else {
    tud_hid_report(REPORT_ID_CONSUMER_CONTROL, &code, sizeof(code));
    seq_state = SEQ_SIMPLE_PRESS;
  }

  return true;
}

// Read the current state of the encoder, determine in which direction it
// moved, and send the appropriate key down event. Key release is handled by
// tud_hid_report_complete_cb.
static void encoder_task(void) {
  uint8_t curr = read_encoder_state();

  // Create an index into the encoder table by combining
  // the previous encoder state and the current encoder state.
  // This is effectively creating a (x,y) tuple.
  uint8_t index = (encoder_prev_state << 2) | curr;
  encoder_prev_state = curr;

  int8_t delta = encoder_table[index];
  if (delta == 0)
    return;

  encoder_accum += delta;

  if (encoder_accum >= config.divider) {
    if (send_key(config.type_cw, config.key_cw, config.mod_cw))
      encoder_accum = 0;
  } else if (encoder_accum <= -config.divider) {
    if (send_key(config.type_ccw, config.key_ccw, config.mod_ccw))
      encoder_accum = 0;
  }
}

int main(void) {
  board_init();
  tusb_init();
  config_load(&config);
  encoder_init();

  // Forces a reboot if the main loop ever stalls (e.g. an unforeseen
  // lockup elsewhere), rather than requiring a power cycle to recover.
  watchdog_enable(WATCHDOG_TIMEOUT_MS, false);

  while (1) {
    tud_task();
    encoder_task();
    watchdog_update();
  }
}

// A bus reset, suspend, or disconnect can abandon an in-flight report
// without ever calling tud_hid_report_complete_cb, which would otherwise
// leave seq_state stuck and the knob unresponsive (and, if a modifier was
// mid-sequence, the host believing it's still held). Reset the sequence on
// every such transition.
void tud_mount_cb(void) { seq_state = SEQ_NONE; }
void tud_umount_cb(void) { seq_state = SEQ_NONE; }
void tud_suspend_cb(bool remote_wakeup_en) {
  (void)remote_wakeup_en;
  seq_state = SEQ_NONE;
}
void tud_resume_cb(void) { seq_state = SEQ_NONE; }

// Triggered when a submitted report transfer itself fails (as opposed to
// tud_hid_report()/tud_hid_n_report() returning false because the endpoint
// was already busy, which the call sites check directly). Recover the same
// way: drop the sequence, and if a modifier might still be held on the
// host, make a best-effort attempt to release it.
void tud_hid_report_failed_cb(uint8_t instance, hid_report_type_t report_type,
                              uint8_t const *report, uint16_t xferred_bytes) {
  (void)report_type;
  (void)report;
  (void)xferred_bytes;

  if (instance != HID_INSTANCE_CONSUMER)
    return;

  bool modifier_may_be_held = seq_state == SEQ_MOD_PRESS_SENT ||
                              seq_state == SEQ_KEY_PRESS_SENT ||
                              seq_state == SEQ_KEY_RELEASE_SENT;
  seq_state = SEQ_NONE;

  if (modifier_may_be_held) {
    uint8_t release[8] = {0};
    tud_hid_n_report(instance, REPORT_ID_KEYBOARD, release, sizeof(release));
  }
}

// Triggered after an HID event has been successfully delivered to the host.
// Advances the send_key() sequence by exactly one report: a plain press is
// followed by its release; a modifier+consumer-key press is followed by the
// consumer key press, then its release, then the modifier release.
void tud_hid_report_complete_cb(uint8_t instance, uint8_t const *report,
                                uint16_t len) {

  // Both keyboard and consumer key events are sent through the
  // HID_INSTANCE_CONSUMER instance.
  if (instance != HID_INSTANCE_CONSUMER || seq_state == SEQ_NONE)
    return;

  uint8_t release[8] = {0};
  bool ok;

  switch (seq_state) {
  case SEQ_SIMPLE_PRESS:
    ok = tud_hid_n_report(instance, report[0], release, len - 1);
    seq_state = SEQ_NONE;
    break;
  case SEQ_MOD_PRESS_SENT:
    ok = tud_hid_report(REPORT_ID_CONSUMER_CONTROL, &seq_code, sizeof(seq_code));
    seq_state = ok ? SEQ_KEY_PRESS_SENT : SEQ_NONE;
    break;
  case SEQ_KEY_PRESS_SENT:
    ok = tud_hid_n_report(instance, report[0], release, len - 1);
    seq_state = ok ? SEQ_KEY_RELEASE_SENT : SEQ_NONE;
    break;
  case SEQ_KEY_RELEASE_SENT:
    ok = tud_hid_n_report(instance, REPORT_ID_KEYBOARD, release, sizeof(release));
    seq_state = SEQ_NONE;
    break;
  default:
    ok = true;
    break;
  }
  (void)ok;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id,
                               hid_report_type_t report_type, uint8_t *buffer,
                               uint16_t reqlen) {
  (void)report_type;
  (void)reqlen;

  // Read current configuration and return it via HID report.
  if (instance == HID_INSTANCE_CONFIG && report_id == REPORT_ID_CONFIG) {
    memcpy(buffer, &config, CONFIG_REPORT_SIZE);
    return CONFIG_REPORT_SIZE;
  }

  return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id,
                           hid_report_type_t report_type, uint8_t const *buffer,
                           uint16_t bufsize) {
  (void)report_type;

  if (instance != HID_INSTANCE_CONFIG)
    return;

  if (report_id == REPORT_ID_CONFIG && bufsize >= CONFIG_REPORT_SIZE) {
    // Receive new configuration via HID report and write it to runtime
    // configuration.
    memcpy(&config, buffer, CONFIG_REPORT_SIZE);
  } else if (report_id == REPORT_ID_COMMAND && bufsize >= COMMAND_REPORT_SIZE) {
    uint8_t cmd = buffer[0];
    if (cmd == CONFIG_CMD_SAVE)
      // Save runtime configuration to flash (persist across reboots).
      config_save(&config);
    else if (cmd == CONFIG_CMD_LOAD)
      // Load configuration from flash (undo any runtime changes).
      config_load(&config);
    else if (cmd == CONFIG_CMD_DEFAULTS)
      // Restore runtime configuration to compiled-in defaults.
      config_set_defaults(&config);
    else if (cmd == CONFIG_CMD_BOOTSEL)
      // Reboot device into bootsel mode.
      reset_usb_boot(0, 0);
  }
}
