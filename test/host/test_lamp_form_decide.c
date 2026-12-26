/* lamp_form_decide.h: when a custom form is stored, and when it is applied. */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include "lamp_form_decide.h"

int main(void)
{
    /* store */
    assert(lamp_form_decide_store(false, 148, 148, -1) == FORM_STORE_UNSUPPORTED);
    assert(lamp_form_decide_store(true, 148, 148, -1) == FORM_STORE_OK);
    assert(lamp_form_decide_store(true, 181, 148, -1) == FORM_STORE_COUNT);
    assert(lamp_form_decide_store(true, 181, 148, 148) == FORM_STORE_OK_RESTART);
    assert(lamp_form_decide_store(true, 181, 150, 148) == FORM_STORE_COUNT);   /* stale agreement */
    assert(lamp_form_decide_store(true, 148, 148, 148) == FORM_STORE_OK);

    /* apply */
    assert(lamp_form_decide_apply(true, true, 148, 148));
    assert(!lamp_form_decide_apply(true, true, 181, 148));
    assert(!lamp_form_decide_apply(false, true, 148, 148));
    assert(!lamp_form_decide_apply(true, false, 148, 148));

    printf("test_lamp_form_decide: ok\n");
    return 0;
}
