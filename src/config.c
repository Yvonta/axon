#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void copy_str(char *dst, int dst_size, const char *src)
{
    if (!dst || dst_size <= 0) return;
    if (!src) src = "";
    snprintf(dst, (size_t)dst_size, "%s", src);
}

static void set_str(char *dst, int dst_size, const char *value)
{
    if (value && *value) copy_str(dst, dst_size, value);
}

static void set_int(int *dst, const char *value)
{
    if (value && *value) *dst = atoi(value);
}

static void apply(CONFIG *v, const char *key, const char *value)
{
    if (!key || !value) return;
    if (strcmp(key, "port") == 0) set_int(&v->port, value);
    else if (strcmp(key, "apibaseurl") == 0) set_str(v->apibaseurl, (int)sizeof(v->apibaseurl), value);
    else if (strcmp(key, "cortexbaseurl") == 0) set_str(v->cortexbaseurl, (int)sizeof(v->cortexbaseurl), value);
    else if (strcmp(key, "cortexapikey") == 0) set_str(v->cortexapikey, (int)sizeof(v->cortexapikey), value);
    else if (strcmp(key, "sttlanguage") == 0) set_str(v->sttlanguage, (int)sizeof(v->sttlanguage), value);
    else if (strcmp(key, "subtitles") == 0) set_int(&v->subtitles, value);
    else if (strcmp(key, "certpath") == 0) set_str(v->certpath, (int)sizeof(v->certpath), value);
    else if (strcmp(key, "keypath") == 0) set_str(v->keypath, (int)sizeof(v->keypath), value);
}

static void apply_env(CONFIG *v, const char *key)
{
    char envname[64];
    snprintf(envname, sizeof(envname), "AXON_%s", key);
    for (char *p = envname; *p; p++)
    {
        if (*p >= 'a' && *p <= 'z') *p = (char)(*p - 'a' + 'A');
    }
    const char *value = getenv(envname);
    if (value && *value) apply(v, key, value);
}

CONFIG *CONFIG_CREATE(const char *path)
{
    CONFIG *v = (CONFIG *)calloc(1, sizeof(CONFIG));
    if (!v) return NULL;

    /* defaults: same values the environment-only code used */
    v->port = 8079;
    copy_str(v->apibaseurl, (int)sizeof(v->apibaseurl), "https://yvonta.net");
    v->subtitles = 0;

    /* config file: key=value lines, # starts a comment */
    if (path)
    {
        FILE *file = fopen(path, "r");
        if (file)
        {
            char line[1024];
            while (fgets(line, (int)sizeof(line), file))
            {
                char *hash = strchr(line, '#');
                if (hash) *hash = '\0';
                char *eq = strchr(line, '=');
                if (!eq) continue;
                *eq = '\0';
                char *key = line;
                char *value = eq + 1;
                while (*key == ' ' || *key == '\t') key++;
                char *end = key + strlen(key);
                while (end > key && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) *--end = '\0';
                while (*value == ' ' || *value == '\t') value++;
                end = value + strlen(value);
                while (end > value && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) *--end = '\0';
                apply(v, key, value);
            }
            fclose(file);
        }
    }

    /* environment wins over the file */
    const char *keys[] = {"port", "apibaseurl", "cortexbaseurl", "cortexapikey",
                          "sttlanguage", "subtitles", "certpath", "keypath", NULL};
    for (int i = 0; keys[i]; i++) apply_env(v, keys[i]);

    return v;
}

void CONFIG_DESTROY(CONFIG *v)
{
    if (!v) return;
    free(v);
}
