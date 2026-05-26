#ifndef CHAR_TEST_DISPLAY_H
#define CHAR_TEST_DISPLAY_H

#include <stdint.h>

#define CHAR_TEST_DISPLAY_PAGE 2u

int char_test_display_init(void);
void char_test_display_show(void);
uint8_t char_test_display_get_page(void);

#endif /* CHAR_TEST_DISPLAY_H */
