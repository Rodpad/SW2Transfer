#pragma once

/* Replaces the stars around **bold**, *italic* and ***both*** with the style marks of
 * card.h. Stars that style nothing stay, and so does the star of "\*", without its
 * backslash. The text never gets longer. */
void markdownConvert(char* text);
