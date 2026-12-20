/* Stream data and CD-DA sectors. Only BINARY files next to the cue sheet
 * are opened, so a sheet cannot name an absolute path or a parent folder. */
#ifndef ESP_PLATFORM
#include "cd_image.h"
#include <string.h>
#include <strings.h>
#include <stdlib.h>

#define MAX_FRAMES 449850u

void cd_image_close(cd_image_t *image)
{
    while (image->tracks) {
        unsigned n = --image->tracks;
        FILE *f = image->track[n].file;
        if (!n || image->track[n-1].file != f) fclose(f);
    }
    memset(image, 0, sizeof(*image));
}

static bool single(cd_image_t *img, FILE *fp)
{
    cd_track_t *t = &img->track[0];
    img->tracks = 1;
    t->file = fp;
    uint8_t hdr[16];
    if (fread(hdr, 1, 16, fp) != 16) return false;
    bool raw = !memcmp(hdr, "\0\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\0", 12);
    t->stride = raw ? 2352 : 2048;
    if (raw) {
        if (hdr[15] != 1) return false;
    } else if (fseek(fp, 16 * 2048, SEEK_SET) || fread(hdr, 1, 6, fp) != 6 ||
               memcmp(hdr + 1, "CD001", 5)) return false;
    long size = fseek(fp, 0, SEEK_END) == 0 ? ftell(fp) : -1;
    if (size < 17L * t->stride || size % t->stride || size / t->stride > MAX_FRAMES) return false;
    t->end = img->count = size / t->stride;
    return true;
}

static bool timestamp(const char *s, unsigned *out)
{
    unsigned m, sec, f;
    char extra;
    if (sscanf(s, "%2u:%2u:%2u %c", &m, &sec, &f, &extra) != 3 || m > 99 || sec >= 60 || f >= 75)
        return false;
    *out = (m * 60 + sec) * 75 + f;
    return true;
}

typedef struct {
    unsigned index, begin, gap;
    bool indexed, pregap;
} cue_index_t;

/* Each FILE has its own frame origin. Convert its track boundaries to
 * byte offsets before adding any synthetic PREGAP to the disc timeline. */
static bool finish_file(cd_image_t *img, unsigned first, const cue_index_t *idx)
{
    if (first == img->tracks) return false;
    FILE *fp = img->track[first].file;
    long bytes = fseek(fp, 0, SEEK_END) ? -1 : ftell(fp);
    if (bytes <= 0 || bytes > 2352L * MAX_FRAMES) return false;
    unsigned offset = 0, frame = 0;
    for (unsigned i = first; i < img->tracks; i++) {
        cd_track_t *t = &img->track[i];
        if (!idx[i].indexed || idx[i].index < frame) return false;
        offset += (idx[i].index - frame) * t->stride;
        if (offset >= (unsigned long)bytes) return false;
        t->offset = offset;
        unsigned length;
        if (i + 1 < img->tracks) {
            unsigned next = idx[i+1].begin;
            if (next <= idx[i].index) return false;
            length = next - idx[i].index;
            offset += length * t->stride;
            frame = next;
        } else {
            if ((bytes - offset) % t->stride) return false;
            length = (bytes - offset) / t->stride;
        }
        /* The first track's lead-in precedes logical sector zero. */
        t->start = img->count + (i ? idx[i].gap + idx[i].index - idx[i].begin : 0);
        t->end = t->start + length;
        if (t->end > MAX_FRAMES) return false;
        img->count = t->end;
    }
    return true;
}

static bool cue(cd_image_t *img, FILE *sheet)
{
    cue_index_t index[99] = {0};
    char line[2048], name[1024] = "";
    unsigned first = 0;
    while (fgets(line, sizeof(line), sheet)) {
        if (!strchr(line, '\n') && !feof(sheet)) return false;
        char key[24], type[32];
        int pos = 0;
        if (sscanf(line, " %23s %n", key, &pos) != 1) continue;
        char *s = line + pos;
        unsigned n;
        if (!strcasecmp(key, "FILE")) {
            if (*name && !finish_file(img, first, index)) return false;
            first = img->tracks;
            if (sscanf(s, *s == '"' ? "\"%1023[^\"]\" %31s" : "%1023s %31s", name, type) != 2 ||
                strcasecmp(type, "BINARY") || strpbrk(name, "/\\:") || name[0] == '.') return false;
            const char *ext = strrchr(name, '.');
            if (!ext || (strcasecmp(ext, ".bin") && strcasecmp(ext, ".iso"))) return false;
        } else if (!strcasecmp(key, "TRACK")) {
            if (!*name || img->tracks == 99 || sscanf(s, "%2u %31s", &n, type) != 2 ||
                n != img->tracks + 1) return false;
            cd_track_t *t = &img->track[img->tracks];
            t->audio = !strcasecmp(type, "AUDIO");
            if (t->audio || !strcasecmp(type, "MODE1/2352")) t->stride = 2352;
            else if (!strcasecmp(type, "MODE1/2048")) t->stride = 2048;
            else return false;
            if (first == img->tracks) {
                size_t dir = 0;
                for (size_t i = 0; img->path[i]; i++)
                    if (img->path[i] == '/' || img->path[i] == '\\') dir = i + 1;
                char path[sizeof(img->path)];
                if (dir + strlen(name) >= sizeof(path)) return false;
                memcpy(path, img->path, dir);
                strcpy(path + dir, name);
                t->file = fopen(path, "rb");
                if (!t->file) return false;
            } else t->file = t[-1].file;
            img->tracks++;
        } else if (!strcasecmp(key, "INDEX")) {
            unsigned at;
            if (img->tracks == first || sscanf(s, "%2u %n", &n, &pos) != 1 || !timestamp(s + pos, &at))
                return false;
            cue_index_t *ix = &index[img->tracks - 1];
            if (n == 0) {
                if (ix->indexed || ix->pregap) return false;
                ix->begin = at;
                ix->pregap = true;
            } else if (n == 1) {
                if (ix->indexed || at < ix->begin) return false;
                if (!ix->pregap) ix->begin = at;
                ix->index = at;
                ix->indexed = true;
            } else if (!ix->indexed) return false;
        } else if (!strcasecmp(key, "PREGAP")) {
            if (img->tracks == first || !timestamp(s, &index[img->tracks - 1].gap)) return false;
        } else if (!strcasecmp(key, "POSTGAP")) return false;
    }
    return !ferror(sheet) && finish_file(img, first, index);
}

bool cd_image_open(cd_image_t *img, const char *path)
{
    if (!path || strlen(path) >= sizeof(img->path)) return false;
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    strcpy(img->path, path);
    const char *ext = strrchr(path, '.');
    if (ext && !strcasecmp(ext, ".cue")) {
        bool ok = cue(img, fp);
        fclose(fp);
        if (ok) return true;
    } else if (single(img, fp)) return true;
    cd_image_close(img);
    return false;
}

unsigned cd_track_at(const cd_image_t *img, unsigned lba)
{
    for (unsigned i = 0; i < img->tracks; i++)
        if (lba < img->track[i].end) return i;
    return img->tracks;
}

bool cd_image_read(cd_image_t *img, unsigned lba, bool audio, uint8_t *dst)
{
    unsigned i = cd_track_at(img, lba);
    if (i == img->tracks) return false;
    cd_track_t *t = &img->track[i];
    if (audio && lba < t->start) {
        memset(dst, 0, 2352);
        return true;
    }
    if (lba < t->start || t->audio != audio) return false;
    unsigned offset = t->offset + (lba - t->start) * t->stride;
    if (!audio && t->stride == 2352) offset += 16;
    size_t bytes = audio ? 2352 : 2048;
    if (fseek(t->file, offset, SEEK_SET) || fread(dst, 1, bytes, t->file) != bytes) return false;
    img->reads++;
    return true;
}
#endif
