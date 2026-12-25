/*
 * A read-only directory of texts the kernel holds, such as its units in
 * /lib/systemd/system: a synthetic tree (synth.c) with one node for each.
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"

#include "espix_fs.h"
#include "espix_fs_priv.h"

static const espix_fs_text_t *s_files;

static size_t text_gen(char *buf, size_t cap, int32_t key)
{
    return MIN(strlcpy(buf, s_files[key].text, cap), cap - 1);
}

esp_err_t espix_fs_texts_add(const char *dir, const espix_fs_text_t *files, int n)
{
    if (s_files != NULL) {
        return ESP_ERR_INVALID_STATE;           /* one directory, so far */
    }
    synth_tree_t *const tree  = heap_caps_calloc(1, sizeof(*tree), MALLOC_CAP_SPIRAM);
    synth_node_t *const nodes = heap_caps_calloc((size_t)n, sizeof(*nodes), MALLOC_CAP_SPIRAM);
    if (tree == NULL || nodes == NULL) {
        heap_caps_free(tree);
        heap_caps_free(nodes);
        return ESP_ERR_NO_MEM;
    }
    for (int i = 0; i < n; i++) {
        const size_t len  = strlen(dir) + 1 + strlen(files[i].name) + 1;
        char *const  path = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
        if (path == NULL) {
            n = i;
            break;
        }
        snprintf(path, len, "%s/%s", dir, files[i].name);
        nodes[i] = (synth_node_t){
            .path = path, .kind = SYNTH_TEXT, .mode = S_IFREG | 0644, .gen_key = text_gen, .key = i,
        };
    }
    *tree = (synth_tree_t){ .prefix = dir, .prefix_len = strlen(dir), .nodes = nodes, .count = n };

    /* The directories it is listed in. */
    char up[64];
    for (const char *p = strchr(dir + 1, '/'); ; p = strchr(p + 1, '/')) {
        strlcpy(up, dir, (p != NULL) ? MIN((size_t)(p - dir) + 1, sizeof(up)) : sizeof(up));
        (void)mkdir(up, 0755);
        if (p == NULL) {
            break;
        }
    }
    s_files = files;
    espix_synth_register_tree(tree);
    return ESP_OK;
}
