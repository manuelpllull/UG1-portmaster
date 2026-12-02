// Text entry on Linux: an on-screen keyboard driven by the pad (padKeys) and drawn by the device over the display
// (image()). A grid of ASCII keys and a row of commands; the D-pad or left stick moves, Cross types, Circle erases,
// Triangle switches case, Square types a space, Start confirms, Select cancels. Held directions repeat.

#include <platform/ime.h>
#include <platform/log.h>
#include <platform/sync.h>
#include <platform/time.h>
#include <cstring>
#include <vector>

namespace pf { namespace ime {

namespace
{

// 5x7 glyphs, rows top first, bit 4 the left column. Index: the character - 32 (space .. 'z').
const uint8_t Font[91][7] = {
    { 0, 0, 0, 0, 0, 0, 0 },                                // ' '
    { 0x04, 0x04, 0x04, 0x04, 0x04, 0x00, 0x04 },           // '!'
    { 0x0A, 0x0A, 0, 0, 0, 0, 0 },                          // '"'
    { 0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A },           // '#'
    { 0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04 },           // '$'
    { 0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03 },           // '%'
    { 0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D },           // '&'
    { 0x0C, 0x04, 0x08, 0, 0, 0, 0 },                       // '''
    { 0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02 },           // '('
    { 0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08 },           // ')'
    { 0, 0x04, 0x15, 0x0E, 0x15, 0x04, 0 },                 // '*'
    { 0, 0x04, 0x04, 0x1F, 0x04, 0x04, 0 },                 // '+'
    { 0, 0, 0, 0, 0x0C, 0x04, 0x08 },                       // ','
    { 0, 0, 0, 0x1F, 0, 0, 0 },                             // '-'
    { 0, 0, 0, 0, 0, 0x0C, 0x0C },                          // '.'
    { 0, 0x01, 0x02, 0x04, 0x08, 0x10, 0 },                 // '/'
    { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E },           // '0'
    { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E },           // '1'
    { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F },           // '2'
    { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E },           // '3'
    { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 },           // '4'
    { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E },           // '5'
    { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E },           // '6'
    { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 },           // '7'
    { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E },           // '8'
    { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C },           // '9'
    { 0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0 },                    // ':'
    { 0, 0x0C, 0x0C, 0, 0x0C, 0x04, 0x08 },                 // ';'
    { 0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02 },           // '<'
    { 0, 0, 0x1F, 0, 0x1F, 0, 0 },                          // '='
    { 0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08 },           // '>'
    { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x00, 0x04 },           // '?'
    { 0x0E, 0x11, 0x01, 0x0D, 0x15, 0x15, 0x0E },           // '@'
    { 0x0E, 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11 },           // 'A'
    { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E },           // 'B'
    { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E },           // 'C'
    { 0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C },           // 'D'
    { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F },           // 'E'
    { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 },           // 'F'
    { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F },           // 'G'
    { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 },           // 'H'
    { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E },           // 'I'
    { 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C },           // 'J'
    { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 },           // 'K'
    { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F },           // 'L'
    { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 },           // 'M'
    { 0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11 },           // 'N'
    { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E },           // 'O'
    { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 },           // 'P'
    { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D },           // 'Q'
    { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 },           // 'R'
    { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E },           // 'S'
    { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 },           // 'T'
    { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E },           // 'U'
    { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 },           // 'V'
    { 0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A },           // 'W'
    { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 },           // 'X'
    { 0x11, 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04 },           // 'Y'
    { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F },           // 'Z'
    { 0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E },           // '['
    { 0, 0x10, 0x08, 0x04, 0x02, 0x01, 0 },                 // '\'
    { 0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E },           // ']'
    { 0x04, 0x0A, 0x11, 0, 0, 0, 0 },                       // '^'
    { 0, 0, 0, 0, 0, 0, 0x1F },                             // '_'
    { 0x08, 0x04, 0x02, 0, 0, 0, 0 },                       // '`'
    { 0, 0, 0x0E, 0x01, 0x0F, 0x11, 0x0F },                 // 'a'
    { 0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x1E },           // 'b'
    { 0, 0, 0x0E, 0x10, 0x10, 0x11, 0x0E },                 // 'c'
    { 0x01, 0x01, 0x0D, 0x13, 0x11, 0x11, 0x0F },           // 'd'
    { 0, 0, 0x0E, 0x11, 0x1F, 0x10, 0x0E },                 // 'e'
    { 0x06, 0x09, 0x08, 0x1C, 0x08, 0x08, 0x08 },           // 'f'
    { 0, 0x0F, 0x11, 0x11, 0x0F, 0x01, 0x0E },              // 'g'
    { 0x10, 0x10, 0x16, 0x19, 0x11, 0x11, 0x11 },           // 'h'
    { 0x04, 0, 0x0C, 0x04, 0x04, 0x04, 0x0E },              // 'i'
    { 0x02, 0, 0x06, 0x02, 0x02, 0x12, 0x0C },              // 'j'
    { 0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12 },           // 'k'
    { 0x0C, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E },           // 'l'
    { 0, 0, 0x1A, 0x15, 0x15, 0x11, 0x11 },                 // 'm'
    { 0, 0, 0x16, 0x19, 0x11, 0x11, 0x11 },                 // 'n'
    { 0, 0, 0x0E, 0x11, 0x11, 0x11, 0x0E },                 // 'o'
    { 0, 0, 0x1E, 0x11, 0x1E, 0x10, 0x10 },                 // 'p'
    { 0, 0, 0x0D, 0x13, 0x0F, 0x01, 0x01 },                 // 'q'
    { 0, 0, 0x16, 0x19, 0x10, 0x10, 0x10 },                 // 'r'
    { 0, 0, 0x0E, 0x10, 0x0E, 0x01, 0x1E },                 // 's'
    { 0x08, 0x08, 0x1C, 0x08, 0x08, 0x09, 0x06 },           // 't'
    { 0, 0, 0x11, 0x11, 0x11, 0x13, 0x0D },                 // 'u'
    { 0, 0, 0x11, 0x11, 0x11, 0x0A, 0x04 },                 // 'v'
    { 0, 0, 0x11, 0x11, 0x15, 0x15, 0x0A },                 // 'w'
    { 0, 0, 0x11, 0x0A, 0x04, 0x0A, 0x11 },                 // 'x'
    { 0, 0, 0x11, 0x11, 0x0F, 0x01, 0x0E },                 // 'y'
    { 0, 0, 0x1F, 0x02, 0x04, 0x08, 0x1F },                 // 'z'
};

// The grid: 4 rows of 10 characters (upper case shown with shift), then the command row.
const char* const Rows[2][4] = {
    { "1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm_.!" },
    { "1234567890", "QWERTYUIOP", "ASDFGHJKL-", "ZXCVBNM_.!" },
};
const int Columns = 10;
const int GridRows = 4;
enum Command { CommandShift, CommandSpace, CommandErase, CommandDone, CommandCount };
const char* const CommandLabels[CommandCount] = { "Aa", "Space", "Del", "OK" };

// Picture: cells of 6x9 glyph pixels at Scale, a title and text line above the grid.
const int Scale = 2;
const int CellWidth = 14, CellHeight = 12;             // in glyph pixels, the glyph centred
const int Margin = 4;
const int ImageWidth = (Columns * CellWidth + 2 * Margin) * Scale;
const int ImageHeight = ((GridRows + 1) * CellHeight + 2 * CellHeight + 2 * Margin) * Scale;
const uint64_t RepeatDelayUs = 400000, RepeatUs = 110000;

const uint32_t Background = 0xE0201810, Panel = 0xFF3A2E22, Selected = 0xFF2F9AF0, TextColour = 0xFFFFFFFF;
const uint32_t Dim = 0xFFB0B0B0, FieldColour = 0xFF000000;

Mutex       s_lock("ime", false);
// Under s_lock.
Result      s_result = ResultNone;
bool        s_open = false;
char        s_title[MaxTitleLength + 1];
char        s_text[MaxTextLength + 1];
uint32_t    s_length = 0, s_maxLength = MaxTextLength;
int         s_row = 1, s_column = 0;    // GridRows: the command row, s_column the command
bool        s_upper = true;
uint32_t    s_held = 0;
uint64_t    s_repeatAt = 0;
std::vector<uint32_t> s_image;
uint32_t    s_version = 0;

void fill(int x, int y, int w, int h, uint32_t colour)
{
    for (int yy = y; yy < y + h; ++yy)
        for (int xx = x; xx < x + w; ++xx)
            if (xx >= 0 && yy >= 0 && xx < ImageWidth && yy < ImageHeight)
                s_image[size_t(yy) * ImageWidth + xx] = colour;
}

// A character at glyph-pixel position (x, y) of the picture.
void glyph(int x, int y, char c, uint32_t colour)
{
    if (c < 32 || c > 'z')
        c = '?';
    const uint8_t* rows = Font[c - 32];
    for (int r = 0; r < 7; ++r)
        for (int b = 0; b < 5; ++b)
            if (rows[r] & (0x10 >> b))
                fill((x + b) * Scale, (y + r) * Scale, Scale, Scale, colour);
}

void text(int x, int y, const char* s, uint32_t colour)
{
    for (; *s; ++s, x += 6)
        glyph(x, y, *s, colour);
}

int textWidth(const char* s)
{
    return int(strlen(s)) * 6 - 1;
}

// Command cells: 10 columns shared out as 2, 4, 2, 2.
const int CommandSpan[CommandCount] = { 2, 4, 2, 2 };
int commandStart(int command)
{
    int x = 0;
    for (int i = 0; i < command; ++i)
        x += CommandSpan[i];
    return x;
}

void redraw()
{
    s_image.assign(size_t(ImageWidth) * ImageHeight, Background);
    // Title and the text field with its cursor.
    text(Margin, Margin + 2, s_title, Dim);
    const int fieldY = Margin + CellHeight;
    fill(Margin * Scale, fieldY * Scale, (ImageWidth - 2 * Margin * Scale), (CellHeight - 1) * Scale, FieldColour);
    const int visible = (Columns * CellWidth - 4) / 6;
    const char* shown = s_text + (int(s_length) > visible - 1 ? s_length - (visible - 1) : 0);
    text(Margin + 2, fieldY + 2, shown, TextColour);
    const int cursor = Margin + 2 + textWidth(shown) + 2;
    fill(cursor * Scale, (fieldY + 2) * Scale, Scale, 7 * Scale, Selected);
    // Grid.
    const int gridY = Margin + 2 * CellHeight;
    for (int r = 0; r < GridRows; ++r)
        for (int c = 0; c < Columns; ++c)
        {
            const bool on = s_row == r && s_column == c;
            const int x = Margin + c * CellWidth, y = gridY + r * CellHeight;
            fill((x + 1) * Scale, (y + 1) * Scale, (CellWidth - 2) * Scale, (CellHeight - 2) * Scale,
                 on ? Selected : Panel);
            glyph(x + (CellWidth - 5) / 2, y + (CellHeight - 7) / 2, Rows[s_upper][r][c], TextColour);
        }
    for (int k = 0; k < CommandCount; ++k)
    {
        const bool on = s_row == GridRows && s_column == k;
        const int x = Margin + commandStart(k) * CellWidth, y = gridY + GridRows * CellHeight;
        const int w = CommandSpan[k] * CellWidth;
        fill((x + 1) * Scale, (y + 1) * Scale, (w - 2) * Scale, (CellHeight - 2) * Scale, on ? Selected : Panel);
        const char* label = CommandLabels[k];
        text(x + (w - textWidth(label)) / 2, y + (CellHeight - 7) / 2, label, TextColour);
    }
    ++s_version;
}

void finish(Result result)
{
    s_open = false;
    s_result = result;
    if (result != ResultConfirmed)
        s_text[0] = 0;
    logInfo("ime: %s", result == ResultConfirmed ? "text entered" : "cancelled");
}

void erase()
{
    if (s_length)
        s_text[--s_length] = 0;
}

void type(char c)
{
    if (s_length < s_maxLength)
    {
        s_text[s_length++] = c;
        s_text[s_length] = 0;
    }
}

void command(int k)
{
    switch (k)
    {
    case CommandShift: s_upper = !s_upper; break;
    case CommandSpace: type(' '); break;
    case CommandErase: erase(); break;
    default:           finish(ResultConfirmed); break;
    }
}

void move(int dx, int dy)
{
    if (dy)
    {
        const int from = s_row;
        s_row = (s_row + dy + GridRows + 1) % (GridRows + 1);
        // Between the grid and the command row the column follows the cells' extents.
        if (from < GridRows && s_row == GridRows)
        {
            int k = 0;
            while (k + 1 < CommandCount && commandStart(k + 1) <= s_column)
                ++k;
            s_column = k;
        }
        else if (from == GridRows && s_row < GridRows)
        {
            s_column = commandStart(s_column);
        }
    }
    if (dx)
    {
        const int count = s_row == GridRows ? CommandCount : Columns;
        s_column = (s_column + dx + count) % count;
    }
}

}

bool requestOpen(const char16_t* title, const char16_t* initial, uint32_t maxLength)
{
    LockGuard guard(s_lock);
    if (s_open || s_result != ResultNone)
        return false;
    s_maxLength = maxLength < 1 ? 1 : maxLength > MaxTextLength ? MaxTextLength : maxLength;
    uint32_t n = 0;
    for (; title && title[n] && n < MaxTitleLength; ++n)
        s_title[n] = title[n] >= 32 && title[n] < 127 ? char(title[n]) : '?';
    s_title[n] = 0;
    s_length = 0;
    for (; initial && initial[s_length] && s_length < s_maxLength; ++s_length)
        s_text[s_length] = initial[s_length] >= 32 && initial[s_length] < 127 ? char(initial[s_length]) : '?';
    s_text[s_length] = 0;
    s_row = 1;
    s_column = 0;
    s_upper = true;
    s_held = ~0u;       // what is held when it opens does nothing until released
    s_open = true;
    s_result = ResultPending;
    redraw();
    logInfo("ime: keyboard open (%s)", s_title);
    return true;
}

void requestClose()
{
    LockGuard guard(s_lock);
    if (s_open)
        finish(ResultFailed);
}

Result takeResult(char* out, size_t size)
{
    LockGuard guard(s_lock);
    const Result result = s_result;
    if (out && size)
        out[0] = 0;
    if (result == ResultPending || result == ResultNone)
        return result;
    if (out && size && result == ResultConfirmed)
    {
        strncpy(out, s_text, size - 1);
        out[size - 1] = 0;
    }
    s_result = ResultNone;
    return result;
}

void padKeys(uint32_t held)
{
    LockGuard guard(s_lock);
    if (!s_open)
        return;
    const uint64_t now = ticksUs();
    if (s_held == ~0u)
    {
        if (held)
            return;
        s_held = 0;
    }
    const uint32_t pressed = held & ~s_held;
    const uint32_t directions = PadUp | PadDown | PadLeft | PadRight;
    uint32_t act = pressed;
    if (pressed & directions)
        s_repeatAt = now + RepeatDelayUs;
    else if ((held & directions) && now >= s_repeatAt)
    {
        act |= held & directions;
        s_repeatAt = now + RepeatUs;
    }
    s_held = held;
    if (!act)
        return;
    if (act & PadUp)    move(0, -1);
    if (act & PadDown)  move(0, 1);
    if (act & PadLeft)  move(-1, 0);
    if (act & PadRight) move(1, 0);
    if (act & PadType)
    {
        if (s_row == GridRows)
            command(s_column);
        else
            type(Rows[s_upper][s_row][s_column]);
    }
    if (act & PadErase)  erase();
    if (act & PadShift)  s_upper = !s_upper;
    if (act & PadSpace)  type(' ');
    if (s_open && (act & PadDone))
        finish(ResultConfirmed);
    if (s_open && (act & PadCancel))
        finish(ResultCancelled);
    if (s_open)
        redraw();
}

bool pending()
{
    LockGuard guard(s_lock);
    return s_open;
}

bool image(uint32_t known, std::vector<uint32_t>& pixels, uint32_t* width, uint32_t* height, uint32_t* version)
{
    LockGuard guard(s_lock);
    if (!s_open)
        return false;
    *width = ImageWidth;
    *height = ImageHeight;
    *version = s_version;
    if (s_version != known)
        pixels = s_image;
    return true;
}

void drawText(uint32_t* pixels, int width, int height, int x, int y, const char* text, int scale, uint32_t colour)
{
    for (; *text; ++text, x += 6 * scale)
    {
        char c = *text;
        if (c < 32 || c > 'z')
            c = '?';
        const uint8_t* rows = Font[c - 32];
        for (int r = 0; r < 7; ++r)
            for (int b = 0; b < 5; ++b)
                if (rows[r] & (0x10 >> b))
                    for (int sy = 0; sy < scale; ++sy)
                        for (int sx = 0; sx < scale; ++sx)
                        {
                            const int px = x + b * scale + sx, py = y + r * scale + sy;
                            if (px >= 0 && py >= 0 && px < width && py < height)
                                pixels[size_t(py) * width + px] = colour;
                        }
    }
}

bool prepareFrame()
{
    return pending();
}

void drawFrame(void* colorSurface, uint32_t width, uint32_t height, uint32_t stride, SceGxmSyncObject* displaySync)
{
    (void)colorSurface;
    (void)width;
    (void)height;
    (void)stride;
    (void)displaySync;
}

void shutdown()
{
}

}}
