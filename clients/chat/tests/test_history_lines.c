/*
 * What chat keeps of a line: the history in memory and its file lorachat.log.
 * The chat source is compiled in with LORACHAT_NO_MAIN; the history file is
 * written to the working folder, so the test changes into the folder it is
 * given.
 *   - a sender that fills its field (19 characters) ends where it ends, in
 *     memory and in the file; a text that fills its field (255 characters)
 *     does so in memory. The stack is filled with 'Z' before each call: a
 *     field without its end mark would run on into those bytes.
 */
#define LORACHAT_NO_MAIN
#include "../lorachat_ncurses_113.c"

static int g_ok = 0, g_fail = 0;

static void expect(const char *name, int cond)
{
    if (cond) {
        g_ok++;
        printf("[ OK ] %s\n", name);
    } else {
        g_fail++;
        printf("[FAIL] %s\n", name);
    }
}

/* Leaves 'Z' in the stack space the next call's frame will use. */
static __attribute__((noinline)) void dirty_stack(void)
{
    volatile char fill[8192];
    for (size_t i = 0; i < sizeof(fill); i++)
        fill[i] = 'Z';
}

/* Line number `index` (from 0) of the history file, without its line feed. */
static int file_line(int index, char *out, size_t out_len)
{
    FILE *f = fopen(CHAT_LOG, "r");
    int got = 0;
    if (!f)
        return 0;
    for (int i = 0; i <= index; i++) {
        got = fgets(out, (int)out_len, f) != NULL;
        if (!got)
            break;
    }
    fclose(f);
    if (got)
        out[strcspn(out, "\n")] = '\0';
    return got;
}

static void full_fields_end_where_they_end(void)
{
    const char *sender19 = "ABCDEFGHIJKLMNOPQRS";
    char text255[MAX_MSG_LEN], want[600], line[600];

    memset(text255, 'x', sizeof(text255) - 1);
    text255[sizeof(text255) - 1] = '\0';

    history_count = 0;
    dirty_stack();
    add_to_history(sender19, "hello", 3);
    expect("a 19-character sender is kept as it is",
           strcmp(chat_history[0].sender, sender19) == 0);
    expect("its text is kept as it is", strcmp(chat_history[0].text, "hello") == 0);
    snprintf(want, sizeof(want), "3|%s|%s|hello", chat_history[0].time_str, sender19);
    expect("the history file holds that sender and text, nothing more",
           file_line(0, line, sizeof(line)) && strcmp(line, want) == 0);

    dirty_stack();
    add_to_history("Ich", text255, 2);
    expect("a 255-character text is kept as it is",
           strcmp(chat_history[1].text, text255) == 0);
}

int main(int argc, char **argv)
{
    /* The history file lands in the working folder: the runner names one. */
    if (argc != 2 || chdir(argv[1]) != 0) {
        fprintf(stderr, "usage: test_history_lines <empty work folder>\n");
        return 1;
    }

    full_fields_end_where_they_end();

    printf("%d OK, %d FAIL\n", g_ok, g_fail);
    return g_fail ? 1 : 0;
}
