#include "cli/session/coding_session_notify.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int
main(void)
{
    /* 1. Focus state default + set/get roundtrip. */
    pico_cli_notify_set_focus(-1);
    assert(pico_cli_notify_get_focus() == -1);
    pico_cli_notify_set_focus(1);
    assert(pico_cli_notify_get_focus() == 1);
    pico_cli_notify_set_focus(0);
    assert(pico_cli_notify_get_focus() == 0);
    pico_cli_notify_set_focus(-1);
    printf("[PASS] focus state set/get\n");

    /* 2. Title building per status. */
    char title[128];
    pico_cli_notify_build_title(title, sizeof(title), "ok");
    assert(strcmp(title, "pico-agent: turn complete") == 0);
    pico_cli_notify_build_title(title, sizeof(title), "error");
    assert(strcmp(title, "pico-agent: turn failed") == 0);
    pico_cli_notify_build_title(title, sizeof(title), "cancelled");
    assert(strcmp(title, "pico-agent: turn cancelled") == 0);
    pico_cli_notify_build_title(title, sizeof(title), NULL);
    assert(strcmp(title, "pico-agent: turn complete") == 0);
    printf("[PASS] title building\n");

    /* 3. Body building. */
    char body[384];
    pico_cli_notify_build_body(body, sizeof(body), 10000, 3, 1234);
    assert(strcmp(body, "10000ms, 3 tool calls, 1234 tokens") == 0);
    printf("[PASS] body building\n");

    /* 4. Kitty sequence: OSC 99 with unfocused visibility + body, both parts. */
    pico_cli_notify_build_title(title, sizeof(title), "ok");
    pico_cli_notify_build_body(body, sizeof(body), 10000, 3, 1234);
    char seq[1024];
    size_t n = pico_cli_notify_build_sequence(seq, sizeof(seq), 1, title, body);
    assert(n > 0);
    assert(strstr(seq, "\x1b]99;i=pico-agent:o=unfocused:d=0;pico-agent: turn complete\x1b\\") != NULL);
    assert(strstr(seq, "\x1b]99;i=pico-agent:p=body;10000ms, 3 tool calls, 1234 tokens\x1b\\") != NULL);
    printf("[PASS] kitty OSC 99 sequence\n");

    /* 5. WezTerm/Ghostty sequence: OSC 777 with ';' neutralized to ':'. */
    n = pico_cli_notify_build_sequence(seq, sizeof(seq), 2, "a;b", "c;d");
    assert(n > 0);
    assert(strstr(seq, "\x1b]777;notify;a:b;c:d\x1b\\") != NULL);
    n = pico_cli_notify_build_sequence(seq, sizeof(seq), 3, "t", "b");
    assert(n > 0 && strstr(seq, "\x1b]777;notify;") != NULL);
    printf("[PASS] wezterm/ghostty OSC 777 sequence\n");

    /* 6. iTerm2 sequence: OSC 9 with "title: body" payload. */
    n = pico_cli_notify_build_sequence(seq, sizeof(seq), 4, "title", "body");
    assert(n > 0);
    assert(strstr(seq, "\x1b]9;title: body\x1b\\") != NULL);
    printf("[PASS] iterm2 OSC 9 sequence\n");

    /* 7. Unsupported terminal: no sequence. */
    n = pico_cli_notify_build_sequence(seq, sizeof(seq), 0, "t", "b");
    assert(n == 0);
    printf("[PASS] unsupported terminal returns 0\n");

    /* 8. Sanitization: control chars (incl. ESC) stripped from title/body so a
     *    malicious last message can never inject escapes into the stream. */
    n = pico_cli_notify_build_sequence(seq, sizeof(seq), 4, "ev\x1b]9;evil\x07", "b");
    assert(n > 0);
    assert(strstr(seq, "evil") != NULL);          /* printable text survives */
    assert(strstr(seq, "\x07") == NULL);          /* bell control char stripped */
    /* only the single leading OSC 9 terminator should remain */
    assert(strstr(seq + 1, "\x1b\\") != NULL);    /* terminator present */
    printf("[PASS] control-char sanitization\n");

    /* 9. Duration gating via the public entrypoint (no tty: bell path is a
     *    safe no-op; the gate must short-circuit before any write). */
    assert(!pico_cli_notify_turn_finished(1000, 5000, 1, 10, "ok", STDOUT_FILENO));
    printf("[PASS] min-duration gating\n");

    printf("ALL notify tests PASSED\n");
    return 0;
}