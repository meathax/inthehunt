/* Standalone importer test. Simulate a machine without System32/tar.exe. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define GetSystemDirectoryW(path, count) 0
#include "../src/world_import.c"

int wmain(int argc, wchar_t **argv)
{
    if (argc != 3) return 2;
    WorldChip chips[2] = {{.file="a", .size=32768, .stride=1},
                          {.file="b", .offset=32768, .size=32768, .stride=1}};
    WorldRegion region = {"test", 65536, chips, 2};
    WorldRegionTable table = {&region, 1, WORLD_REGIONS_METADATA_SHA256};
    uint8_t data[65536], digest[32];
    for (int i = 0; i < 2; ++i) {
        memset(data + i * 32768, 'A' + i, 32768);
        if (!hash_buffer(BCRYPT_SHA1_ALGORITHM, data + i * 32768, 32768, digest)) return 3;
        memcpy(chips[i].sha1, digest, 20);
    }
    wchar_t error[512], path[PATH_CHARS];
    if (!world_import_rom(&table, argv[1], argv[2], error, 512)) {
        fwprintf(stderr, L"%ls\n", error);
        return 1;
    }
    size_t size;
    if (!join(path, argv[2], L"test.bin")) return 4;
    uint8_t *image = read_file(path, &size, sizeof data);
    int ok = image && size == sizeof data && !memcmp(image, data, size);
    free(image);
    return ok ? 0 : 5;
}
