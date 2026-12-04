/* Test-only Linux CPU shim link: -Wl,--wrap=cuvs_vram_free_bytes_on.
 * The independent SQL driver publishes a complete sample via rename. */
#include <stdio.h>
#include <stdlib.h>

extern size_t __real_cuvs_vram_free_bytes_on(int);

size_t
__wrap_cuvs_vram_free_bytes_on(int device)
{
    const char *path = getenv("ISOLATION_TEST_FREE_SAMPLE");
    if (!path)
        return __real_cuvs_vram_free_bytes_on(device);
    FILE *file = fopen(path, "r");
    if (!file)
        return __real_cuvs_vram_free_bytes_on(device);
    size_t sample;
    if (fscanf(file, "%zu", &sample) != 1)
        abort();
    fclose(file);
    return sample;
}
