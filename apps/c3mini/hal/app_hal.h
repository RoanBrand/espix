/* espix's board layer for the esp32-c3-mini UI: what this build carries, as the upstream SDL layer's app_hal.h chooses it. */
#ifndef DRIVER_H
#define DRIVER_H

/* Faces at 240x240; each also needs its directory in CMakeLists.txt's C3_FACES. */
#define ENABLE_FACE_75_2            /* Analog */
#define ENABLE_FACE_RADAR           /* Radar */
#define ENABLE_FACE_KENYA           /* Kenya */
#define ENABLE_FACE_WFB_RESIZED     /* WFB */

#define ENABLE_GAME_RACING
#define ENABLE_GAME_SIMON

#define ENABLE_APP_CALENDAR
#define ENABLE_APP_SAMPLE
#define ENABLE_APP_TOUCH_TEST
#define ENABLE_APP_NAVIGATION
#define ENABLE_APP_CONTACTS
#define ENABLE_APP_TIMER

#ifdef __cplusplus
extern "C" {
#endif

void hal_setup(void);
void hal_loop(void);

#ifdef __cplusplus
}
#endif

#endif /* DRIVER_H */
