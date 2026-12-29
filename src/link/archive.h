/* A Unix ar archive or a Windows static or import library. */
#ifndef ARCHIVE_H
#define ARCHIVE_H

#include "object/object.h"

typedef struct {
    const char *name;
    const char *data; /* points inside the archive's own bytes: not a copy, not owned */
    size_t length;
} ArchiveMember;

typedef struct {
    Arena *arena;
    const char *name;
    VECTOR(ArchiveMember) members;
} Archive;

typedef struct {
    VECTOR(Archive) inputs;
    struct ArchiveSearch *active;
} Archives;

const char *ar_add(Archives *archives, Arena *arena, const char *name, const char *data, size_t length);

void archive_init(Archive *archive, Arena *arena);

/* Parses GNU, Microsoft and BSD/Darwin Unix ar archives into a flat list of
 * members. Symbol indexes are skipped because the linkers scan the members
 * directly. Returns NULL on success or a diagnostic on invalid input. */
const char *ar_read(Archive *archive, const char *data, size_t length);

typedef struct {
    void *context;
    bool (*needed)(void *context, const char *name, const char *comdat);
    bool (*pull)(void *context, const char *archive, const ArchiveMember *member);
    bool (*fallback)(void *context);
} ArchiveResolver;

/* Resolve primary names in input order before considering fallback names.
 * Notify the current search when an object introduces a new reference. */
void ar_pull(Archives *archives, IrTarget target, const ArchiveResolver *resolver);
void ar_request(Archives *archives, const char *name);
const char *ar_member_name(Arena *arena, const char *archive, const ArchiveMember *member);

/* Bundles members with the target platform's symbol index. On success, the
 * caller owns *data. On failure, returns a diagnostic and leaves it unset. */
const char *ar_write(IrTarget target, const ArchiveMember *members, uint32_t count,
                     char **data, size_t *length);

#endif
