#include <assert.h>
#include "../src/menu_buttons.h"
int main(void) {
    struct menu_buttons b = {0};
    int a = KEY_CODE_ALT, x = KEY_CODE_MODE;
    assert(menu_button(&b,a,x,0,1)==PRESS_NONE);
    assert(menu_button(&b,a,x,1,2)==PRESS_NONE);
    assert(menu_button(&b,a,x,0,62)==PRESS_SELECT);
    assert(menu_button(&b,a,a,1,80)==PRESS_NONE);
    assert(menu_button(&b,a,a,0,100)==PRESS_NONE);
    assert(menu_button(&b,a,a,1,640)==PRESS_NONE);
    assert(menu_tick(&b,680)==PRESS_NONE);
    assert(menu_button(&b,a,a,0,700)==PRESS_BACK);
    assert(menu_tick(&b,1300)==PRESS_NONE);
    menu_button(&b,a,a,1,1400);
    menu_button(&b,a,a,0,1500);
    assert(menu_tick(&b,2049)==PRESS_NONE);
    assert(menu_tick(&b,2050)==PRESS_SELECT);
    assert(menu_tick(&b,2100)==PRESS_NONE);
    menu_button(&b,a,x,1,2200);
    assert(menu_tick(&b,3100)==PRESS_BACK);
    assert(menu_button(&b,a,x,0,3110)==PRESS_BACK);
    menu_button(&b,a,a,1,3200);
    assert(menu_tick(&b,4100)==PRESS_BACK);
}
