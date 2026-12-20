#pragma once
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>

typedef struct {
    FILE *file;
    unsigned start, end;            /* INDEX 01 and exclusive end, in disc frames */
    unsigned offset, stride;        /* byte offset of INDEX 01 in file */
    bool audio;
} cd_track_t;

typedef struct {
    char path[1400];
    unsigned tracks, count, reads;
    cd_track_t track[99];
} cd_image_t;

bool cd_image_open(cd_image_t *image, const char *path);
void cd_image_close(cd_image_t *image);
unsigned cd_track_at(const cd_image_t *image, unsigned lba);
bool cd_image_read(cd_image_t *image, unsigned lba, bool audio, uint8_t *dst);
