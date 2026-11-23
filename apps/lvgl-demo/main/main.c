/*
 * lvgl-demo: LVGL's widgets demo or its benchmark, on the screen, with LVGL linked into
 * the app (user/lvgl/lv_espix.h).
 *
 *   lvgl-demo [-s WxH] [-t SECONDS] [widgets|benchmark]
 *
 * -s takes the screen at that size while the app runs; -t quits after that long. The
 * benchmark prints one line per scene and quits. SIGINT, SIGTERM and SIGHUP give the screen back.
 */
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lv_espix.h"
#include "demos/lv_demos.h"

static volatile sig_atomic_t s_stop;

static void on_signal(int sig)
{
    (void)sig;
    s_stop = 1;
}

static void on_timeout(lv_timer_t *t)
{
    (void)t;
    s_stop = 1;
}

static void on_benchmark_end(const lv_demo_benchmark_summary_t *sum)
{
    printf("benchmark: scene, cpu %%, fps, render ms, flush ms\n");
    /* The summary has already taken each scene's first sample, the previous scene's, off its count. */
    for (const lv_demo_benchmark_scene_dsc_t *sc = sum->scenes; sc->create_cb != NULL; sc++) {
        const uint32_t n = sc->measurement_cnt;
        if (n == 0 || sc->fps_avg == 0) {
            continue;
        }
        printf("benchmark: %s, %u, %u, %u, %u\n", sc->name, (unsigned)(sc->cpu_avg_usage / n),
               (unsigned)(sc->fps_avg / n), (unsigned)(sc->render_avg_time / n),
               (unsigned)(sc->flush_avg_time / n));
    }
    if (sum->valid_scene_cnt > 0) {
        printf("benchmark: all, %u, %u, %u, %u\n", (unsigned)(sum->total_avg_cpu / sum->valid_scene_cnt),
               (unsigned)(sum->total_avg_fps / sum->valid_scene_cnt),
               (unsigned)(sum->total_avg_render_time / sum->valid_scene_cnt),
               (unsigned)(sum->total_avg_flush_time / sum->valid_scene_cnt));
    }
    fflush(stdout);
    s_stop = 1;
}

static void usage(void)
{
    fprintf(stderr, "usage: lvgl-demo [-s WxH] [-t SECONDS] [widgets|benchmark]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int w = 0, h = 0, secs = 0, c;

    while ((c = getopt(argc, argv, "s:t:")) != -1) {
        if (c == 's' && sscanf(optarg, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
            continue;
        }
        if (c == 't' && (secs = atoi(optarg)) > 0) {
            continue;
        }
        usage();
    }
    const char *demo = (optind < argc) ? argv[optind] : "widgets";
    if (strcmp(demo, "widgets") != 0 && strcmp(demo, "benchmark") != 0) {
        usage();
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);

    /* The benchmark measures drawing, so it draws as fast as it can, not at a viewer's pace --
     * unless LV_ESPIX_PACE says otherwise. */
    if (strcmp(demo, "benchmark") == 0) {
        setenv("LV_ESPIX_PACE", "0", 0);
    }
    lv_init();
    lv_display_t *d = lv_espix_display_create(w, h);
    if (d == NULL) {
        fprintf(stderr, "lvgl-demo: no screen to draw on ('vnc start' first?)\n");
        lv_deinit();
        return 1;
    }
    lv_espix_pointer_create(d);
    lv_espix_keypad_create(d);

    if (strcmp(demo, "benchmark") == 0) {
        lv_demo_benchmark_set_end_cb(on_benchmark_end);
        lv_demo_benchmark();
    } else {
        lv_sysmon_hide_performance(d);
        lv_demo_widgets();
    }
    if (secs > 0) {
        lv_timer_set_repeat_count(lv_timer_create(on_timeout, (uint32_t)secs * 1000u, NULL), 1);
    }

    lv_espix_run(&s_stop);
    lv_deinit();
    return 0;
}
