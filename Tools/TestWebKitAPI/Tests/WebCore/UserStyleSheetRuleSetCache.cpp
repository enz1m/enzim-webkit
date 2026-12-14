/*
 * Copyright (C) 2026 enzim. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"

#include "TestPageHarness.h"
#include <WebCore/CSSParserContext.h>
#include <WebCore/DocumentInlines.h>
#include <WebCore/Element.h>
#include <WebCore/ExtensionStyleSheets.h>
#include <WebCore/StyleComputedStyle+GettersInlines.h>
#include <WebCore/StyleComputedStyle.h>
#include <WebCore/StyleComputedStyleProperties+GettersInlines.h>
#include <WebCore/StyleSheetContents.h>

namespace TestWebKitAPI {

using namespace WebCore;

static void addUserCSS(Document& document, ASCIILiteral css)
{
    auto sheet = StyleSheetContents::create(CSSParserContext(document));
    sheet->setIsUserStyleSheet(true);
    sheet->parseString(css);
    document.extensionStyleSheets().addUserStyleSheet(WTF::move(sheet));
}

static TestPageHarness createPageWithBox()
{
    auto harness = TestPageHarness::create();
    harness.loadHTML("<html><body><div id=\"box\">hello</div></body></html>"_s);
    return harness;
}

TEST(UserStyleSheetRuleSetCache, IdenticalSelectorsDifferentDeclarationsDoNotCollide)
{
    auto pageA = createPageWithBox();
    addUserCSS(pageA.document(), "div { opacity: 0.25; }"_s);
    pageA.document().updateStyleIfNeeded();
    auto boxA = pageA.getElementById("box"_s);
    ASSERT_NE(boxA, nullptr);
    auto* styleA = boxA->computedStyle();
    ASSERT_NE(styleA, nullptr);
    EXPECT_FLOAT_EQ(styleA->opacity().value.value.value, 0.25f);

    auto pageB = createPageWithBox();
    addUserCSS(pageB.document(), "div { opacity: 0.75; }"_s);
    pageB.document().updateStyleIfNeeded();
    auto boxB = pageB.getElementById("box"_s);
    ASSERT_NE(boxB, nullptr);
    auto* styleB = boxB->computedStyle();
    ASSERT_NE(styleB, nullptr);
    EXPECT_FLOAT_EQ(styleB->opacity().value.value.value, 0.75f);
}

TEST(UserStyleSheetRuleSetCache, IdenticalSelectorsDifferentOrderDoNotCollide)
{
    auto pageA = createPageWithBox();
    addUserCSS(pageA.document(), "div { opacity: 0.25; }"_s);
    addUserCSS(pageA.document(), "div { opacity: 0.5; }"_s);
    pageA.document().updateStyleIfNeeded();
    auto* styleA = pageA.getElementById("box"_s)->computedStyle();
    ASSERT_NE(styleA, nullptr);
    EXPECT_FLOAT_EQ(styleA->opacity().value.value.value, 0.5f);

    auto pageB = createPageWithBox();
    addUserCSS(pageB.document(), "div { opacity: 0.5; }"_s);
    addUserCSS(pageB.document(), "div { opacity: 0.25; }"_s);
    pageB.document().updateStyleIfNeeded();
    auto* styleB = pageB.getElementById("box"_s)->computedStyle();
    ASSERT_NE(styleB, nullptr);
    EXPECT_FLOAT_EQ(styleB->opacity().value.value.value, 0.25f);
}

#if ENABLE(CONTENT_EXTENSIONS)
TEST(UserStyleSheetRuleSetCache, ContentExtensionDoesNotCollideWithUserStyleSheet)
{
    auto pageExt = createPageWithBox();
    pageExt.document().extensionStyleSheets().addDisplayNoneSelector("ext-test"_s, "div"_s, 1);
    pageExt.document().updateStyleIfNeeded();
    EXPECT_TRUE(pageExt.getElementById("box"_s)->computedStyleIsDisplayNone());

    auto pageExt2 = createPageWithBox();
    pageExt2.document().extensionStyleSheets().addDisplayNoneSelector("ext-test"_s, "div"_s, 1);
    pageExt2.document().updateStyleIfNeeded();
    EXPECT_TRUE(pageExt2.getElementById("box"_s)->computedStyleIsDisplayNone());

    auto pageUser = createPageWithBox();
    addUserCSS(pageUser.document(), "div { opacity: 0.5; }"_s);
    pageUser.document().updateStyleIfNeeded();
    auto boxUser = pageUser.getElementById("box"_s);
    EXPECT_FALSE(boxUser->computedStyleIsDisplayNone());
    auto* styleUser = boxUser->computedStyle();
    ASSERT_NE(styleUser, nullptr);
    EXPECT_FLOAT_EQ(styleUser->opacity().value.value.value, 0.5f);
}

TEST(UserStyleSheetRuleSetCache, NestingContentExtensionSelectorsDoNotCollide)
{
    auto pageA = TestPageHarness::create();
    pageA.loadHTML("<html><body><div id=\"a\" class=\"a\">A</div><div id=\"b\" class=\"b\">B</div></body></html>"_s);
    pageA.document().extensionStyleSheets().addDisplayNoneSelector("ext-nest"_s, "& .a"_s, 1);
    pageA.document().updateStyleIfNeeded();
    EXPECT_TRUE(pageA.getElementById("a"_s)->computedStyleIsDisplayNone());
    EXPECT_FALSE(pageA.getElementById("b"_s)->computedStyleIsDisplayNone());

    auto pageB = TestPageHarness::create();
    pageB.loadHTML("<html><body><div id=\"a\" class=\"a\">A</div><div id=\"b\" class=\"b\">B</div></body></html>"_s);
    pageB.document().extensionStyleSheets().addDisplayNoneSelector("ext-nest"_s, "& .b"_s, 1);
    pageB.document().updateStyleIfNeeded();
    EXPECT_FALSE(pageB.getElementById("a"_s)->computedStyleIsDisplayNone());
    EXPECT_TRUE(pageB.getElementById("b"_s)->computedStyleIsDisplayNone());
}
#endif

} // namespace TestWebKitAPI
