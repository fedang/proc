#include <stddef.h>

__attribute__((aligned(32))) int c_aligned32 = 55;

extern const int __start_lang_test_sec[];
extern const int __stop_lang_test_sec[];

int verify_section(void)
{
    ptrdiff_t n = __stop_lang_test_sec - __start_lang_test_sec;
    int sum = 0;
    ptrdiff_t i;

    if (n != 2)
        return 1;
    for (i = 0; i < n; i++)
        sum += __start_lang_test_sec[i];
    return sum == 333 ? 0 : 2;
}
