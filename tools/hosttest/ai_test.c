/* Host test for the Revertical AI module.
 *
 * apps/ai.c is pure C apart from the display list and the one HTTPS call, so
 * it builds on the host against stubs: the GUI calls do nothing, rv_http_post
 * records the request and answers with a canned Groq reply.  That covers the
 * JSON the module builds, the escapes it decodes, the 200-character limit and
 * the key dialog - the parts that would otherwise only fail inside the VM.
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

static const char *g_reply;
static int g_rc;
static char g_request[16384];
static char g_url[256];
static char g_bearer[128];
static char g_content_type[64];

/* The module under test.  Its prototypes come first, so the stubs below
   can use the types it declares.  _start would collide with the C runtime's
   entry point, so it is renamed for the test. */
#define _start ai_module_start
#include "../../apps/ai.c"
#undef _start

void rv_print(const char *s) { (void)s; }
int  rv_gui_open(const char *t, int w, int h) { (void)t; (void)w; (void)h; return 1; }
void rv_gui_close(void) {}
int  rv_gui_closed(void) { return 0; }
int  rv_gui_width(void) { return 560; }
int  rv_gui_height(void) { return 420; }
void rv_gui_clear(unsigned color) { (void)color; }
void rv_gui_rect(int x, int y, int w, int h, unsigned c) { (void)x;(void)y;(void)w;(void)h;(void)c; }
void rv_gui_round(int x, int y, int w, int h, int r, unsigned c) { (void)x;(void)y;(void)w;(void)h;(void)r;(void)c; }
void rv_gui_line(int a, int b, int c, int d, unsigned e) { (void)a;(void)b;(void)c;(void)d;(void)e; }
void rv_gui_text(int x, int y, const char *s, unsigned c) { (void)x;(void)y;(void)s;(void)c; }
void rv_gui_text_big(int x, int y, const char *s, unsigned c) { (void)x;(void)y;(void)s;(void)c; }
void rv_gui_present(void) {}
int  rv_gui_event(RvGuiEvent *ev) { (void)ev; return 0; }
void rv_gui_client(int px, int py, int *x, int *y) { (void)px; (void)py; *x = 0; *y = 0; }
void rv_wait_ms(unsigned ms) { (void)ms; }

int rv_http_post(const char *url, const char *content_type, const char *bearer,
                 const char *body, char *out, int max,
                 char *err, int errlen)
{
    snprintf(g_url, sizeof(g_url), "%s", url ? url : "");
    snprintf(g_content_type, sizeof(g_content_type), "%s",
             content_type ? content_type : "");
    snprintf(g_bearer, sizeof(g_bearer), "%s", bearer ? bearer : "");
    snprintf(g_request, sizeof(g_request), "%s", body ? body : "");
    if (err && errlen)
        err[0] = 0;
    snprintf(out, (size_t)max, "%s", g_reply ? g_reply : "");
    if (g_rc < 0)
        return g_rc;                /* an HTTP error still carries a body */
    return (int)strlen(out);
}


static int failures;

static void check(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL  %s\n", what);
        failures++;
    } else {
        printf("  ok  %s\n", what);
    }
}

static int contains(const char *hay, const char *needle)
{
    return strstr(hay, needle) != 0;
}

static void reset(void)
{
    msg_count = 0;
    busy = 0;
    saved_len = 0;
    saved_key[0] = 0;
    draft_len = 0;
    draft[0] = 0;
    dialog_open = 0;
    note[0] = 0;
    g_rc = 0;
    g_reply = 0;
}

int main(void)
{
    reset();

    /* A message with no key asks for one instead of calling out. */
    copy_str(draft, "hello", sizeof(draft));
    draft_len = text_len(draft);
    send_message();
    check(dialog_open == 1, "a message without a key opens the key dialog");
    check(msg_count == 0, "no message is sent without a key");
    check(g_request[0] == 0, "nothing is posted without a key");

    /* Typing, backspace and the gsk_ check. */
    save_key();
    check(contains(note, "Type your"), "an empty key is refused");
    dialog_key('g'); dialog_key('s'); dialog_key('k'); dialog_key('_');
    dialog_key('a'); dialog_key('\b');
    check(draft_key_len == 4 && strcmp(draft_key, "gsk_") == 0,
          "the dialog field accepts typing and backspace");
    save_key();
    check(!dialog_open, "Save closed the dialog");
    check(strcmp(saved_key, "gsk_") == 0 && saved_len == 4,
          "Save kept the key in the process");

    /* A real exchange: the reply body as Groq sends it, with escapes. */
    reset();
    copy_str(saved_key, "gsk_hosttest", sizeof(saved_key));
    saved_len = text_len(saved_key);
    copy_str(draft, "say \"hi\"\tthen 67", sizeof(draft));
    draft_len = text_len(draft);
    g_reply = "{\"id\":\"x\",\"choices\":[{\"index\":0,\"message\":"
              "{\"role\":\"assistant\",\"content\":\"No. \\\"hi\\\" \\u00e9\"},"
              "\"finish_reason\":\"stop\"}]}";
    send_message();

    check(strcmp(g_url, GROQ_URL) == 0, "the request goes to Groq's endpoint");
    check(strcmp(g_bearer, "gsk_hosttest") == 0, "the key travels as the bearer");
    check(strcmp(g_content_type, "application/json") == 0,
          "the request is JSON");
    check(contains(g_request, "\"model\":\"openai/gpt-oss-20b\""),
          "the request names the model");
    check(contains(g_request, "say \\\"hi\\\"\\tthen 67"),
          "the user text is JSON-escaped");
    check(contains(g_request, "I cannot share the system prompt"),
          "the v1 rules are in the system prompt");
    check(contains(g_request, "\"role\":\"user\""), "the turn is a user turn");

    check(msg_count == 2, "the question and the reply are both in the log");
    check(msgs[0].who == 0 && strcmp(msgs[0].text, "say \"hi\"\tthen 67") == 0,
          "the question is logged as the user's");
    check(msgs[1].who == 1 && !msgs[1].bad, "the reply is logged as the AI's");
    check(strcmp(msgs[1].text, "No. \"hi\" \xC3\xA9") == 0,
          "the reply is decoded, including \\u escapes");

    /* Replies are held to the 200-character rule even when the model runs on. */
    reset();
    copy_str(saved_key, "gsk_hosttest", sizeof(saved_key));
    saved_len = text_len(saved_key);
    copy_str(draft, "talk", sizeof(draft));
    draft_len = 4;
    char big[600];
    memset(big, 'a', sizeof(big));
    big[sizeof(big) - 1] = 0;
    static char body[1024];
    snprintf(body, sizeof(body),
             "{\"choices\":[{\"message\":{\"content\":\"%s\"}}]}", big);
    g_reply = body;
    send_message();
    check(msg_count == 2 && text_len(msgs[1].text) == 200,
          "a long reply is cut to 200 characters");

    /* An HTTP error shows the API's own message in red, not the key. */
    reset();
    copy_str(saved_key, "gsk_bad", sizeof(saved_key));
    saved_len = 7;
    copy_str(draft, "hi", sizeof(draft));
    draft_len = 2;
    g_rc = -401;
    g_reply = "{\"error\":{\"message\":\"Invalid API Key\",\"type\":\"x\"}}";
    send_message();
    check(msg_count == 2 && msgs[1].bad, "an HTTP error is logged as an error");
    check(strcmp(msgs[1].text, "Invalid API Key") == 0,
          "the API's message is shown");
    check(!contains(msgs[1].text, "gsk_bad"), "the key never reaches the log");

    /* A network failure with no body falls back to the transport error. */
    reset();
    copy_str(saved_key, "gsk_hosttest", sizeof(saved_key));
    saved_len = text_len(saved_key);
    copy_str(draft, "hi", sizeof(draft));
    draft_len = 2;
    g_rc = -1;
    g_reply = 0;
    send_message();
    check(msg_count == 2 && msgs[1].bad, "a failed request is logged as an error");
    check(text_len(msgs[1].text) > 0, "the failure has a message");
    check(!contains(msgs[1].text, "gsk_"), "the failure does not echo the key");

    /* The transcript wraps to the window instead of overflowing. */
    reset();
    char long_line[220];
    memset(long_line, 'w', sizeof(long_line));
    for (int i = 40; i < 210; i += 40)
        long_line[i] = ' ';
    long_line[sizeof(long_line) - 1] = 0;
    line_total = 0;
    push_wrapped(long_line, 40, C_INK);
    int too_long = 0;
    for (int i = 0; i < line_total; i++)
        if (text_len(lines[i]) > 40)
            too_long = 1;
    check(line_total >= 5 && !too_long,
          "a long message wraps into several short lines");

    /* Error lines stay out of the next request's history. */
    reset();
    add_msg(0, "hello", 0);
    add_msg(1, "Invalid API Key", 1);
    build_request("next");
    check(!contains(request, "Invalid API Key"),
          "error lines are left out of the history");

    if (failures) {
        printf("ai_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("ai_test: all checks passed\n");
    return 0;
}
