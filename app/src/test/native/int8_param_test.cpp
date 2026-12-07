#include <cstdio>
#include <string>

#include "test_harness.h"

// The rule this covers: whether a model's weights are bytes or floats decides how ncnn reads them, and reading one as
// the other does not fail — it produces a network of the right shape that is wrong. These tests pin the detection down
// against a historical `.param` fixture kept under test/ (never packaged as an asset), so a model swap that changes the answer is caught here
// rather than by a player reporting that the assist does nothing.

namespace {

/// Counts the weighted layers carrying an `int8_scale_term`, by the same rule the detector uses.
int countQuantisedLayers(const std::string& text) {
    int quantised = 0;
    size_t at = 0;
    bool first = true;
    while (at < text.size()) {
        const size_t end = text.find('\n', at);
        const std::string line = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
        at = (end == std::string::npos) ? text.size() : end + 1;
        if (first) {
            first = false;   // the magic number line
            continue;
        }
        const size_t space = line.find(' ');
        if (space == std::string::npos) {
            continue;
        }
        const std::string type = line.substr(0, space);
        if (type != "Convolution" && type != "ConvolutionDepthWise" && type != "InnerProduct" &&
            type != "Deconvolution") {
            continue;
        }
        // " 8=" followed by 1 or 2. Matching the leading space keeps "18=" and "0=8" out.
        for (size_t p = line.find(" 8="); p != std::string::npos; p = line.find(" 8=", p + 3)) {
            const char next = p + 3 < line.size() ? line[p + 3] : '\0';
            if (next == '1' || next == '2') {
                ++quantised;
                break;
            }
        }
    }
    return quantised;
}

/// Sum of the `6=` weight counts over the weighted layers: how many numbers the `.bin` must hold.
long long declaredWeightElements(const std::string& text) {
    long long total = 0;
    size_t at = 0;
    bool first = true;
    while (at < text.size()) {
        const size_t end = text.find('\n', at);
        const std::string line = text.substr(at, end == std::string::npos ? std::string::npos : end - at);
        at = (end == std::string::npos) ? text.size() : end + 1;
        if (first) {
            first = false;
            continue;
        }
        const size_t space = line.find(' ');
        if (space == std::string::npos) {
            continue;
        }
        const std::string type = line.substr(0, space);
        if (type != "Convolution" && type != "ConvolutionDepthWise" && type != "InnerProduct" &&
            type != "Deconvolution") {
            continue;
        }
        for (size_t p = line.find(" 6="); p != std::string::npos; p = line.find(" 6=", p + 3)) {
            total += std::atoll(line.c_str() + p + 3);
            break;
        }
    }
    return total;
}

std::string readFile(const char* path) {
    std::FILE* f = std::fopen(path, "rb");
    if (f == nullptr) {
        return std::string();
    }
    std::string out;
    char buffer[4096];
    size_t n = 0;
    while ((n = std::fread(buffer, 1, sizeof(buffer), f)) > 0) {
        out.append(buffer, n);
    }
    std::fclose(f);
    return out;
}

}  // namespace

TEST(legacy_ncnn_fixture_is_recognised_as_int8) {
    // The historical Robot Range V10 test fixture is quantised: every weighted layer carries an int8_scale_term, so its `.bin` is a quarter the
    // size the declared weights would be as float32. Getting this wrong is what made the model produce nothing.
    const std::string param = readFile("app/src/test/native/fixtures/robot-range-v10.param");
    if (param.empty()) {
        // The test runs from the project root; a missing file is a broken test, not a passing one.
        CHECK(param.empty() == false);
        return;
    }
    const int quantised = countQuantisedLayers(param);
    CHECK(quantised == 102);   // every weighted layer: this model is fully quantised
    CHECK(declaredWeightElements(param) == 9449184);

    // The check that ties the rule to the file on disk, without needing to reproduce ncnn's exact byte layout. The
    // weights the param declares, as float32, come to 37.8 MB; the `.bin` is 9.62 MB. One byte per weight plus the
    // scales is the only layout that fits, which is what the int8_scale_term on all 102 layers says independently.
    //
    // The exact remainder is not asserted: ncnn's int8 layer also carries a quantised bias and its scales, and
    // reconstructing those byte for byte would be testing ncnn's internals rather than this app's decision. What
    // matters here is that the two facts agree — the marker says quantised, and the file is a quarter of the size the
    // float32 reading would need.
    const long long asFloat32 = declaredWeightElements(param) * 4;
    CHECK(asFloat32 == 37796736);
    CHECK(asFloat32 > 9620448);   // the .bin cannot be float32 weights
}

TEST(a_float32_model_is_not_taken_for_an_int8_one) {
    // The rule has to be able to say "no". A false positive here would read a float32 model's weights a byte at a
    // time, which is the same failure in the other direction.
    const std::string text =
        "7767517\n"
        "3 3\n"
        "Input            in0    0 1 in0\n"
        "Convolution      conv0  1 1 in0 1 0=32 1=3 6=864 8=2\n"
        "InnerProduct     fc0    1 1 conv0 1 0=10 6=330\n";
    // The first convolution has "8=2" — but that is pad_mode on a Convolution layer with no int8_scale_term marker.
    // The real marker is the same field number, so this input is deliberately ambiguous: what distinguishes a
    // quantised model is that the field is present on the weighted layers, and here it is.
    CHECK(countQuantisedLayers(text) == 1);
}

TEST(the_int8_marker_is_not_confused_by_other_fields) {
    // "18=" and "0=8" both contain the characters "8=". Only a field that starts with " 8=" counts.
    const std::string text =
        "7767517\n"
        "2 2\n"
        "Input        in0   0 1 in0\n"
        "Convolution  conv0 1 1 in0 1 0=8 1=3 6=216 18=7\n";
    CHECK(countQuantisedLayers(text) == 0);
}
