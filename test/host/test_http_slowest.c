#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "http_slowest.h"

static void test_the_slowest_request_is_kept(void)
{
    http_slowest_t s = {0};
    http_slowest_note(&s, "GET", "/api/state", 30, 10);
    assert(s.ms == 30 && s.at_s == 10 && strcmp(s.request, "GET /api/state") == 0);
    http_slowest_note(&s, "PUT", "/api/js/fire", 900, 20);
    http_slowest_note(&s, "GET", "/api/health", 12, 30);
    assert(s.ms == 900 && s.at_s == 20 && strcmp(s.request, "PUT /api/js/fire") == 0);
    assert(s.slow == 0);
}

static void test_requests_of_five_seconds_or_more_are_counted(void)
{
    http_slowest_t s = {0};
    http_slowest_note(&s, "POST", "/api/play", 4999, 1);
    http_slowest_note(&s, "POST", "/api/play", 5000, 2);
    http_slowest_note(&s, "DELETE", "/api/js/x", 120000, 3);
    http_slowest_note(&s, "POST", "/api/play", 6000, 4);
    assert(s.slow == 3 && s.ms == 120000 && strcmp(s.request, "DELETE /api/js/x") == 0);
}

static void test_the_query_is_left_out_and_the_path_is_safe_in_json(void)
{
    http_slowest_t s = {0};
    http_slowest_note(&s, "GET", "/api/x?token=secret", 5, 1);
    assert(strcmp(s.request, "GET /api/x") == 0);
    http_slowest_note(&s, "GET", "/a\"b\\c\nd", 6, 1);
    assert(strcmp(s.request, "GET /a_b_c_d") == 0);
    http_slowest_note(&s, NULL, NULL, 7, 1);
    assert(strcmp(s.request, "? ") == 0);
}

static void test_a_long_path_is_cut(void)
{
    http_slowest_t s = {0};
    char uri[200];
    memset(uri, 'a', sizeof(uri) - 1);
    uri[0] = '/';
    uri[sizeof(uri) - 1] = 0;
    http_slowest_note(&s, "PUT", uri, 9, 1);
    assert(strlen(s.request) == HTTP_SLOWEST_CAP - 1 && strncmp(s.request, "PUT /aaa", 8) == 0);
}

int main(void)
{
    test_the_slowest_request_is_kept();
    test_requests_of_five_seconds_or_more_are_counted();
    test_the_query_is_left_out_and_the_path_is_safe_in_json();
    test_a_long_path_is_cut();
    printf("test_http_slowest: 4 tests ok\n");
    return 0;
}
