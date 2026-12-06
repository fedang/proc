int c_counter = 10;
int c_renamed_var = 20;

int c_add(int a, int b)
{
    return a + b;
}

int c_mul_impl(int a, int b)
{
    return a * b;
}

extern int lang_exported_var;
extern int lang_custom_var;
int lang_exported_fn(int x);
int lang_custom_fn(int x);
int lang_linkname_fn(int x);

int same_name_collision(void)
{
    return 77;
}

int c_verify_exports(void)
{
    if (lang_exported_var != 3 || lang_custom_var != 4)
        return 1;
    lang_exported_var = 30;
    lang_custom_var = 40;
    if (lang_exported_fn(5) != 6)
        return 2;
    if (lang_custom_fn(5) != 7)
        return 3;
    if (lang_linkname_fn(5) != 8)
        return 4;
    return same_name_collision() == 77 ? 0 : 5;
}
