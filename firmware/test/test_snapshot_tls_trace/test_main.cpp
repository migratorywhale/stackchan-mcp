#include <unity.h>
#include "snapshot_tls_trace.h"

using snapshot_tls::Observer;
constexpr int wantRead = -0x6900, wantWrite = -0x6880;
void setUp() {}
void tearDown() {}

void test_want_write_then_wait_expires() {
    Observer t;
    t.beginSend();
    t.onTlsReturn(wantRead);
    t.onTlsReturn(wantWrite);
    t.endSend(-1);
    TEST_ASSERT_EQUAL(-1, t.failure.senderCode);
    TEST_ASSERT_EQUAL(wantWrite, t.failure.tlsCode);
    TEST_ASSERT_EQUAL_STRING("want_write", snapshot_tls::kind(t.failure, wantRead, wantWrite));
}
void test_hard_error_preserved_separately_from_sender_result() {
    Observer t;
    t.beginSend();
    t.onTlsReturn(-0x4e);
    t.endSend(-1);
    TEST_ASSERT_EQUAL(-0x4e, t.failure.tlsCode);
    TEST_ASSERT_EQUAL_STRING("tls_error", snapshot_tls::kind(t.failure, wantRead, wantWrite));
}
void test_transient_want_followed_by_progress_is_not_failure() {
    Observer t;
    t.beginSend();
    t.onTlsReturn(wantRead);
    t.onTlsReturn(64);
    t.endSend(64);
    TEST_ASSERT_FALSE(t.failure.sawTls);
    TEST_ASSERT_NULL(snapshot_tls::kind(t.failure, wantRead, wantWrite));
}
void test_missing_lower_write_does_not_borrow_previous_code() {
    Observer t;
    t.beginSend();
    t.onTlsReturn(wantRead);
    t.endSend(-1);
    TEST_ASSERT_EQUAL_STRING("want_read", snapshot_tls::kind(t.failure, wantRead, wantWrite));
    t.beginSend();
    t.endSend(-1);
    TEST_ASSERT_FALSE(t.failure.sawTls);
    TEST_ASSERT_NULL(snapshot_tls::kind(t.failure, wantRead, wantWrite));
}
void test_zero_distinct_from_unobserved() {
    Observer t;
    t.beginSend();
    t.onTlsReturn(0);
    t.endSend(-1);
    TEST_ASSERT_TRUE(t.failure.sawTls);
    TEST_ASSERT_EQUAL_STRING("zero", snapshot_tls::kind(t.failure, wantRead, wantWrite));
}
int main() {
    UNITY_BEGIN();
    RUN_TEST(test_want_write_then_wait_expires);
    RUN_TEST(test_hard_error_preserved_separately_from_sender_result);
    RUN_TEST(test_transient_want_followed_by_progress_is_not_failure);
    RUN_TEST(test_missing_lower_write_does_not_borrow_previous_code);
    RUN_TEST(test_zero_distinct_from_unobserved);
    return UNITY_END();
}
