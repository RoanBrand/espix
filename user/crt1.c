/* A dynamic executable's start, after crt0.S: libc.so does the rest (libespix/start.c). */
int main(int argc, char **argv, char **envp);
void __libc_start_main(int (*main)(int, char **, char **), int argc, char **argv, char **envp)
    __attribute__((noreturn));

void __espix_start(int argc, char **argv, char **envp)
{
    __libc_start_main(main, argc, argv, envp);
}
