// Create a simple test runner since we don't have GTest
#include <iostream>
#include <vector>
#include <string>
#include <functional>
#include <utility>

#define ASSERT_EQ(a, b) \
    if ((a) != (b)) { \
        std::cerr << "Assertion failed: " << #a << " == " << #b \
                  << " (" << (a) << " vs " << (b) << ")" << std::endl; \
        std::exit(1); \
    }

#define ASSERT_TRUE(a) \
    if (!(a)) { \
        std::cerr << "Assertion failed: " << #a << std::endl; \
        std::exit(1); \
    }

// Forward declarations
void TestFindReferences();
void TestIsImmediateOperand();
void TestUrlDecode();

int main() {
    std::cout << "Running z3lsp utils tests..." << std::endl;
    TestFindReferences();
    TestIsImmediateOperand();
    TestUrlDecode();
    std::cout << "All tests passed!" << std::endl;
    return 0;
}

#include "utils.h"

void TestFindReferences() {
    std::string text = R"(
Label:
    lda #$00
    jsr Label
    ; This is a comment about Label
    db "String with Label inside"
    dw Label
)";
    std::string token = "Label";
    /*
    Expected matches:
    Line 1: Label:
    Line 3: jsr Label
    Line 6: dw Label
    
    Ignored:
    Line 4: ; comment
    Line 5: "string"
    */

    auto refs = z3lsp::FindReferencesInText(text, token);
    
    ASSERT_EQ(refs.size(), 3);
    
    // Check line numbers (0-indexed)
    // Label: (line 1, which is index 1 because R"( starts with newline?)
    // Actually R"( followed by newline means first char is newline.
    // Line 0: empty (newline)
    // Line 1: Label:
    ASSERT_EQ(refs[0].line, 1);
    ASSERT_EQ(refs[0].column, 0);

    // Line 3: jsr Label (4 spaces indentation)
    ASSERT_EQ(refs[1].line, 3);
    
    // Line 6: dw Label
    ASSERT_EQ(refs[2].line, 6);
}

void TestIsImmediateOperand() {
    using z3lsp::IsImmediateOperand;

    ASSERT_TRUE(IsImmediateOperand("  LDA.w #"));
    ASSERT_TRUE(IsImmediateOperand("  CMP #"));
    ASSERT_TRUE(IsImmediateOperand("  LDA #<"));
    ASSERT_TRUE(IsImmediateOperand("  LDA.b #("));
    ASSERT_TRUE(IsImmediateOperand(".loop: CPX #"));
    ASSERT_TRUE(IsImmediateOperand("  %Macro(#"));

    ASSERT_TRUE(!IsImmediateOperand("  LDA "));
    ASSERT_TRUE(!IsImmediateOperand("  JSL "));
    ASSERT_TRUE(!IsImmediateOperand("  dl "));
    ASSERT_TRUE(!IsImmediateOperand("  LDA #$10 : STA "));
    ASSERT_TRUE(!IsImmediateOperand("  %Macro(#$10, "));
    ASSERT_TRUE(!IsImmediateOperand("  db \"#\", "));
}

void TestUrlDecode() {
    using z3lsp::UrlDecode;
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"", ""},
        {"a+b.asm", "a+b.asm"},
        {"folder%20name/main.asm", "folder name/main.asm"},
        {"%2f%2F%41%61", "//Aa"},
        {"%E2%98%83.asm", "\xE2\x98\x83.asm"},
        {"\xE2\x98\x83.asm", "\xE2\x98\x83.asm"},
        {"%2520", "%20"},
        {"%", "%"},
        {"%2", "%2"},
        {"%GG", "%GG"},
        {"%2G", "%2G"},
        {"%G2", "%G2"},
        {"%+1", "%+1"},
        {"%-1", "%-1"},
        {"% 1", "% 1"},
        {"%1 ", "%1 "},
        {"%2G%20main.asm", "%2G main.asm"},
    };
    for (const auto& [encoded, decoded] : cases) {
        ASSERT_EQ(UrlDecode(encoded), decoded);
    }
    ASSERT_EQ(z3lsp::UriToPath("file:///project%20name/%E2%98%83.asm"),
              "/project name/\xE2\x98\x83.asm");
    ASSERT_EQ(z3lsp::UriToPath("file:///project/%2G.asm"), "/project/%2G.asm");
    std::cout << "URL decoding: " << cases.size()
              << " cases and 2 URI consumer cases passed." << std::endl;
}
