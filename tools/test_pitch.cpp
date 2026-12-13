// Run from the repository root after tools/build_pitch.py.
#include "safir_pitch.h"
#include <cassert>
#include <string>

int main() {
    SafirPitchContour c{};
    assert(safir_pitch_contour("ア・カペラ", "2", &c) && c.end[0] == 6 && c.count == 3);
    char choices_to_filter[] = "4,0,3,HL";
    assert(safir_pitch_filter("すま", choices_to_filter) == 2 && !strcmp(choices_to_filter, "0,HL"));
    assert(safir_pitch_contour("できる", "LHL,2", &c) && c.count == 3 && !c.final_drop);
    assert(safir_pitch_contour("きょう", "HHL", &c) && c.count == 1 && c.final_drop);
    assert(safir_pitch_contour("は", "LH", &c) && c.final_rise);
    assert(!safir_pitch_contour("できる", "LH", &c));
    assert(!safir_pitch_contour("できる", "H2", &c));
    assert(safir_pitch_contour("できる", "2", &c) && !c.first_high && !c.final_drop &&
           c.count == 3 && c.end[0] == 3 && c.end[1] == 6 && c.end[2] == 9);
    assert(safir_pitch_contour("きょう", "1", &c) && c.first_high && c.count == 2 && c.end[0] == 6);
    assert(safir_pitch_contour("キュート", "2,1", &c) && c.count == 3 && c.end[0] == 6 && c.end[1] == 9);
    assert(safir_pitch_contour("にほん", "0", &c) && !c.final_drop && c.count == 2);
    assert(safir_pitch_contour("にほん", "3", &c) && c.final_drop && c.count == 2);
    assert(safir_pitch_contour("きって", "2", &c) && c.count == 3);
    assert(safir_pitch_contour("め", "1", &c) && c.first_high && c.final_drop && c.count == 1);
    assert(!safir_pitch_contour("め", "2", &c) && !safir_pitch_contour("目", "1", &c));
    assert(!safir_pitch_contour("め", "", &c) && !safir_pitch_contour("\xe3", "0", &c));
    FILE *index = fopen("dist/pitch.bin", "rb");
    FILE *source = fopen(".cache/accents.txt", "rb");
    assert(index && source);
    char example[64];
    assert(safir_pitch_lookup(index, "出来る", "できる", example, sizeof(example)));
    char row[1024], pitch[64];
    unsigned count = 0;
    while (fgets(row, sizeof(row), source)) {
        char *reading = strchr(row, '\t');
        assert(reading);
        *reading++ = 0;
        char *accent = strchr(reading, '\t');
        assert(accent);
        *accent++ = 0;
        assert(safir_pitch_lookup(index, row, reading, pitch, sizeof(pitch)));
        const std::string choices = std::string(",") + pitch + ",";
        const char *digits = "0123456789";
        while (*(accent += strcspn(accent, digits))) {
            size_t n = strspn(accent, digits);
            assert(choices.find("," + std::string(accent, n) + ",") != std::string::npos);
            accent += n;
        }
        ++count;
    }
    assert(count == 124137);
    assert(!safir_pitch_lookup(index, "missing", "missing", pitch, sizeof(pitch)));
    assert(!safir_pitch_lookup(index, row, "", pitch, 0));
    assert(!safir_pitch_lookup(source, row, "", pitch, sizeof(pitch)));
    printf("Pitch lookup passed for %u source rows\n", count);
    fclose(index);
    fclose(source);
}
