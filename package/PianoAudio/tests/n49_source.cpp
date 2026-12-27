// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "AudioControl.h"
#if __has_include("AudioDataSource.h")
#include "AudioDataSource.h"
#endif
#include <any>
#include <cassert>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

constexpr uint32_t tag(const char (&s)[5])
{
    return (uint32_t(s[0]) << 24) | (uint32_t(s[1]) << 16) | (uint32_t(s[2]) << 8) | uint32_t(s[3]);
}

// Preserve the types and contents retained by each IORegistry collection.
struct Number {
    uint32_t value;
    static Number *withNumber(uint32_t value, unsigned bits) {
        assert(bits == 32);
        return new Number{value};
    }
    void release() { delete this; }
};
struct String {
    std::string value;
    static String *withCString(const char *s) { return new String{s}; }
    void release() { delete this; }
};
struct Array {
    std::vector<std::any> entries;
    static Array *withCapacity(unsigned) { return new Array; }
    template <class T> bool setObject(T *v) { entries.emplace_back(*v); return true; }
    void release() { delete this; }
};
struct Dictionary {
    std::map<std::string, std::any> fields;
    static Dictionary *withCapacity(unsigned) { return new Dictionary; }
    template <class T> bool setObject(const char *key, T *v) { fields[key] = *v; return true; }
    void release() { delete this; }
    uint32_t number(const char *key) const { return std::any_cast<Number>(fields.at(key)).value; }
    const Array &array(const char *key) const { return std::any_cast<const Array &>(fields.at(key)); }
};

// Resolve a device's current source against the available items, as HAL does.
static std::string sourceName(const Array &controls, uint32_t scope, uint32_t expected)
{
    for (const auto &entry : controls.entries) {
        const auto &d = std::any_cast<const Dictionary &>(entry);
        if (d.number("base class") != tag("slct") || d.number("class") != tag("dsrc") ||
            d.number("scope") != scope || d.number("element") != 0)
            continue;
        assert(d.number("control ID") > 2 && std::any_cast<bool>(d.fields.at("read only")));
        const auto &properties = d.array("property selectors").entries;
        for (uint32_t selector : {tag("scci"), tag("scai"), tag("scin")}) {
            bool found = false;
            for (const auto &p : properties) found |= std::any_cast<Number>(p).value == selector;
            assert(found);
        }
        const auto &items = d.array("selectors").entries;
        assert(items.size() == 1);
        const auto &item = std::any_cast<const Dictionary &>(items.front());
        if (d.number("value") == expected && item.number("value") == expected)
            return std::any_cast<String>(item.fields.at("name")).value;
    }
    return {};
}

// Compile the device's actual controls() with collection stand-ins.
using OSArray = Array;
using OSNumber = Number;
using OSString = String;
using OSDictionary = Dictionary;
const bool yes = true;
const bool *kOSBooleanTrue = &yes;
enum { ControlVolume = 1, ControlMute, ControlDataSource,
       LevelBaseClass, LevelClass, MuteBaseClass, MuteClass };
bool setNumber(Dictionary *d, const char *key, uint32_t value) {
    Number n{value};
    return d->setObject(key, &n);
}
Dictionary *makeControl(unsigned id, unsigned base, unsigned, unsigned, bool, bool, unsigned) {
    auto *d = Dictionary::withCapacity(2);
    setNumber(d, "control ID", id);
    setNumber(d, "base class", base);
    return d;
}
struct PianoAudioDevice {
    bool isInput;
    unsigned volumePercent = 100;
    bool masterMute = false;
    unsigned channels() const { return 2; }
    Array *controls() const;
};
#include "controls.inc"

int main()
{
    for (bool input : {false, true}) {
        Array *published = PianoAudioDevice{input}.controls();
        if (!published || published->entries.size() != 3) {
            std::puts("missing data source in device controls");
            if (published) published->release();
            return 1;
        }
        Array &controls = *published;
        const uint32_t scope = input ? tag("inpt") : tag("outp");
        const uint32_t source = input ? tag("imic") : tag("ispk");
        assert(sourceName(controls, scope, source) == (input ? "Internal Microphone" : "Internal Speakers"));
        assert(sourceName(controls, input ? tag("outp") : tag("inpt"), source).empty());
        auto &control = std::any_cast<Dictionary &>(controls.entries.back());
        control.fields["value"] = Number{0};
        assert(sourceName(controls, scope, source).empty());
        published->release();
    }
    std::puts("audio data source: PASS (named, read-only, scoped Mic and Speaker)");
}
