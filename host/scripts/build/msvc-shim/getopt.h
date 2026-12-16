/* T1 local probe shim: getopt/getopt_long for MSVC (static, per-TU).
 * No mingw code; compact BSD-style implementation. */
#pragma once
#include <string.h>
#include <stdio.h>

static char *optarg;
static int optind = 1, opterr = 1, optopt;

static inline int getopt(int argc, char *const argv[], const char *optstring) {
    static int sp = 1;
    optarg = 0;
    if (sp == 1) {
        if (optind >= argc || argv[optind][0] != '-' || argv[optind][1] == 0)
            return -1;
        if (strcmp(argv[optind], "--") == 0) { optind++; return -1; }
    }
    optopt = argv[optind][sp];
    if (optopt == ':' || !strchr(optstring, optopt)) {
        if (opterr) fprintf(stderr, "%s: illegal option -- %c\n", argv[0], optopt);
        if (argv[optind][++sp] == 0) { optind++; sp = 1; }
        return '?';
    }
    if (strchr(optstring, ':')) {
        if (argv[optind][sp + 1] != 0) {
            optarg = (char *)&argv[optind][sp + 1];
            optind++; sp = 1;
        } else if (optind + 1 >= argc) {
            if (opterr) fprintf(stderr, "%s: option requires an argument -- %c\n", argv[0], optopt);
            optind++; sp = 1;
            return '?';
        } else {
            optarg = argv[optind + 1];
            optind += 2; sp = 1;
        }
    } else {
        sp++;
        if (argv[optind][sp] == 0) { optind++; sp = 1; }
    }
    return optopt;
}

struct option { const char *name; int has_arg; int *flag; int val; };

static inline int getopt_long(int argc, char *const argv[], const char *optstring,
                              const struct option *longopts, int *longindex) {
    static int sp = 1;
    optarg = 0;
    if (sp == 1) {
        if (optind >= argc || argv[optind][0] != '-' || argv[optind][1] == 0)
            return -1;
        if (strcmp(argv[optind], "--") == 0) { optind++; return -1; }
        if (argv[optind][1] == '-') {
            /* long option: --name[=arg] */
            const char *name = argv[optind] + 2;
            const char *eq = strchr(name, '=');
            size_t nlen = eq ? (size_t)(eq - name) : strlen(name);
            int i;
            for (i = 0; longopts[i].name; i++) {
                if (strlen(longopts[i].name) == nlen && strncmp(longopts[i].name, name, nlen) == 0) {
                    optind++;
                    if (longopts[i].has_arg) {
                        if (eq) optarg = (char *)(eq + 1);
                        else if (optind < argc) optarg = argv[optind++];
                        else { if (opterr) fprintf(stderr, "%s: option '--%s' requires an argument\n", argv[0], longopts[i].name); return '?'; }
                    }
                    if (longindex) *longindex = i;
                    if (longopts[i].flag) { *longopts[i].flag = longopts[i].val; return 0; }
                    return longopts[i].val;
                }
            }
            if (opterr) fprintf(stderr, "%s: unrecognized option '--%s'\n", argv[0], name);
            return '?';
        }
    }
    return getopt(argc, argv, optstring);
}