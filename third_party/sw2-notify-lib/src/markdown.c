#include "markdown.h"

#include <stdbool.h>
#include <stddef.h>

#include "card.h"

/* A number of stars is also a set of styles: 1 is italic, 2 is bold, 3 is both. */
#define STYLE_ITALIC 1u
#define STYLE_BOLD 2u
#define STYLE_ALL (STYLE_ITALIC | STYLE_BOLD)

static bool isBlank(char character) {
    return character == '\0' || character == ' ' || character == '\n' || character == '\t';
}

static size_t countStars(const char* text) {
    size_t count = 0;
    while (text[count] == '*') {
        count++;
    }
    return count;
}

/* Returns whether stars that end all these styles follow. Such stars touch the end of a
 * word, so that "*.nso and *.nro" stays as it is. */
static bool hasEnd(const char* text, size_t styles) {
    char previous = '\0';
    while (*text != '\0') {
        if (text[0] == '\\' && text[1] == '*') {
            previous = '*';
            text += 2;
            continue;
        }
        const size_t stars = countStars(text);
        if (stars != 0 && stars <= STYLE_ALL && !isBlank(previous) &&
            (stars & styles) == styles) {
            return true;
        }
        text += stars != 0 ? stars : 1;
        previous = text[-1];
    }
    return false;
}

void markdownConvert(char* text) {
    const char* input = text;
    char* output = text;
    char previous = '\0';
    size_t open_styles = 0;
    while (*input != '\0') {
        if (input[0] == '\\' && input[1] == '*') {
            *output++ = previous = '*';
            input += 2;
            continue;
        }
        const size_t stars = countStars(input);
        if (stars == 0) {
            *output++ = previous = *input++;
            continue;
        }
        input += stars;
        size_t changed_styles = 0;
        if (stars <= STYLE_ALL) {
            if (!isBlank(previous)) {
                // These stars can end fewer styles than they are: the others stay.
                changed_styles = open_styles & stars;
            }
            if ((open_styles & stars) == 0 && !isBlank(*input) && hasEnd(input, stars)) {
                changed_styles = stars;
            }
        }
        open_styles ^= changed_styles;
        if ((changed_styles & STYLE_BOLD) != 0) {
            *output++ = CARD_BOLD_MARK;
        }
        if ((changed_styles & STYLE_ITALIC) != 0) {
            *output++ = CARD_ITALIC_MARK;
        }
        for (size_t i = changed_styles; i < stars; i++) {
            *output++ = '*';
        }
        previous = '*';
    }
    *output = '\0';
}
