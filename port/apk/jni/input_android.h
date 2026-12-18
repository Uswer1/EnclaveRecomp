/* input_android.h -- the port's input contract.
 *
 * Included by input_android.c (the producer/consumer ring) and available to the
 * Win32 shim (port/win32/src/user32.c) so a future direct poll can bypass the
 * message pump.  Nothing here allocates, blocks, or talks to the JVM.
 *
 * EVENT MODEL
 *   The Android UI thread is the single producer: it calls
 *   Java_org_enclave_port_EnclaveInput_pushEvent -> input_push().
 *   Exactly one consumer may call input_poll() / input_pop(); by default that
 *   is the pump thread created in input_android.c, which forwards each event to
 *   the Win32 shim as WM_KEYDOWN/WM_KEYUP/WM_MOUSEMOVE/... plus
 *   win32_set_key_state().  Build with -DINPUT_NO_PUMP_THREAD=1 to suppress the
 *   thread and let the guest's own loop call input_poll() instead.
 *
 *   input_poll() packs each event into TWO consecutive uint32 words so the
 *   signature can stay the simple `int input_poll(uint32_t*, int)` the port
 *   spec asks for:
 *
 *       word[2*i + 0] = (type << 16) | (code & 0xFFFF)
 *       word[2*i + 1] = ((x & 0xFFFF) << 16) | (y & 0xFFFF)
 *
 *   `max` is the number of EVENTS, so the buffer must hold max*2 uint32 words.
 *   The return value is the number of events written (0 when empty).
 */
#ifndef ENCLAVE_INPUT_ANDROID_H
#define ENCLAVE_INPUT_ANDROID_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Event types.  Must stay in sync with EnclaveInput.java. */
#define INPUT_EV_NONE          0
#define INPUT_EV_KEY_DOWN      1
#define INPUT_EV_KEY_UP        2
#define INPUT_EV_TOUCH_DOWN    3
#define INPUT_EV_TOUCH_MOVE    4
#define INPUT_EV_TOUCH_UP      5
#define INPUT_EV_TOUCH_CANCEL  6
#define INPUT_EV_PAUSE         7
#define INPUT_EV_RESUME        8
/* Relative mouse-look delta, in engine client pixels: x = dx, y = dy.  Added
 * to the last absolute pointer position the touch path published, so the
 * DirectInput mouse shim reports exactly this delta (no clamp to the 1280x720
 * client rect, no button state change, no Win32 mouse message).  Needs the
 * touch axes switch on; see input_android.c. */
#define INPUT_EV_MOUSE_MOVE    9
/* Synthetic mouse button without moving the pointer: code = 0 left / 1 right,
 * x = 1 down / 0 up.  Used by the on-screen gamepad (Attack = mouse1, Jump =
 * mouse2); a click must not turn the camera. */
#define INPUT_EV_MOUSE_BUTTON  10

/* Synthetic "mouse button" codes.  Real DirectInput scancodes are 8-bit
 * (0x01..0xDD); anything >= 0x100 is port-defined and never aliases a key. */
#define INPUT_DIK_MOUSE_LEFT   0x100
#define INPUT_DIK_MOUSE_RIGHT  0x101
#define INPUT_DIK_MOUSE_MIDDLE 0x102

/* Unpacked event, for consumers that prefer a struct over the packed words. */
typedef struct input_event {
  uint16_t type;   /* INPUT_EV_* */
  uint16_t code;   /* DIK scancode (keys) / pointer id (touch) / mouse button */
  int16_t  x;      /* screen x (touch) or repeat count (keys) */
  int16_t  y;      /* screen y (touch) or hardware scancode (keys) */
} input_event;

/* --- producer (Android UI thread); lock-free, never blocks --------------- */
int  input_push(uint16_t type, uint16_t code, int x, int y);

/* --- consumer (exactly one thread) --------------------------------------- */
int  input_poll(uint32_t *events, int max);   /* packed, see header comment */
int  input_pop(input_event *ev);              /* 1 = got one, 0 = empty      */
int  input_pending(void);                     /* queued events, diagnostics  */

/* Start the Win32-forwarding pump thread early.  pushEvent() starts it on its
 * own the first time; call this from the platform init if you want the thread
 * to exist before the player touches anything. */
void input_start_pump(void);

/* Release every key the port believes is down (no stuck keys across pause).
 * Enqueues an internal pause event; safe from any thread. */
void input_release_all(void);

/* Turn the Win32 forwarding on/off.  While paused, incoming events are drained
 * and dropped so the ring cannot overflow. */
void input_set_paused(int paused);

/* SREC_INPUT_TOUCH switch (default off): when enabled, a touch also publishes
 * the pointer position to the DirectInput mouse shim, so the guest sees real
 * lX/lY movement.  Java reaches this through EnclaveInput.setTouchEnabled();
 * input_android.c also honours the SREC_INPUT_TOUCH environment variable. */
void input_set_touch_enabled(int on);
int  input_touch_enabled(void);

#ifdef __cplusplus
}
#endif

#endif /* ENCLAVE_INPUT_ANDROID_H */
