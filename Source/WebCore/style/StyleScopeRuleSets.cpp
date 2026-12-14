/*
 * Copyright (C) 1999 Lars Knoll (knoll@kde.org)
 *           (C) 2004-2005 Allan Sandfeld Jensen (kde@carewolf.com)
 * Copyright (C) 2006, 2007 Nicholas Shanks (webkit@nickshanks.com)
 * Copyright (C) 2005, 2006, 2007, 2008, 2009, 2010, 2011, 2012 Apple Inc. All rights reserved.
 * Copyright (C) 2007 Alexey Proskuryakov <ap@webkit.org>
 * Copyright (C) 2007, 2008 Eric Seidel <eric@webkit.org>
 * Copyright (C) 2008, 2009 Torch Mobile Inc. All rights reserved. (http://www.torchmobile.com/)
 * Copyright (c) 2011, Code Aurora Forum. All rights reserved.
 * Copyright (C) Research In Motion Limited 2011. All rights reserved.
 * Copyright (C) 2013 Google Inc. All rights reserved.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * along with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "config.h"
#include "StyleScopeRuleSets.h"

#include "CSSPropertyParser.h"
#include "CSSSelectorParser.h"
#include "CSSStyleSheet.h"
#include "CSSViewTransitionRule.h"
#include "DeclarationOrigin.h"
#include "DocumentInlines.h"
#include "DocumentPage.h"
#include "ExtensionStyleSheets.h"
#include "FrameLoader.h"
#include "HTMLNames.h"
#include "LocalFrame.h"
#include "LocalFrameLoaderClient.h"
#include "MediaQueryEvaluator.h"
#include "Page.h"
#include "RuleSetBuilder.h"
#include "StyleDocumentScope.h"
#include "StyleResolver.h"
#include "StyleSheetContents.h"
#include <JavaScriptCore/ConsoleTypes.h>
#include <ranges>
#include <wtf/MainThread.h>
#include <wtf/PointerComparison.h>

namespace WebCore {
namespace Style {

ScopeRuleSets::ScopeRuleSets(Resolver& styleResolver)
    : m_authorStyle(RuleSet::create())
    , m_styleResolver(styleResolver)
{
}

ScopeRuleSets::~ScopeRuleSets()
{
    RELEASE_ASSERT(!m_isInvalidatingStyleWithRuleSets);
}

RuleSet* ScopeRuleSets::userAgentMediaQueryStyle() const
{
    updateUserAgentMediaQueryStyleIfNeeded();
    return m_userAgentMediaQueryStyle.get();
}

void ScopeRuleSets::updateUserAgentMediaQueryStyleIfNeeded() const
{
    if (!UserAgentStyle::mediaQueryStyleSheet)
        return;

    auto ruleCount = UserAgentStyle::mediaQueryStyleSheet->ruleCount();
    if (m_userAgentMediaQueryStyle && ruleCount == m_userAgentMediaQueryRuleCountOnUpdate)
        return;
    m_userAgentMediaQueryRuleCountOnUpdate = ruleCount;

    // Media queries on user agent sheet need to evaluated in document context. They behave like author sheets in this respect.
    auto& mediaQueryEvaluator = m_styleResolver.mediaQueryEvaluator();

    m_userAgentMediaQueryStyle = RuleSet::create();

    RuleSetBuilder builder(*m_userAgentMediaQueryStyle, mediaQueryEvaluator, &m_styleResolver);
    SUPPRESS_UNCOUNTED_ARG builder.addRulesFromSheet(*UserAgentStyle::mediaQueryStyleSheet);
}

RuleSet* ScopeRuleSets::dynamicViewTransitionsStyle() const
{
    return m_dynamicViewTransitionsStyle.get();
}

RuleSet* ScopeRuleSets::userStyle() const
{
    if (m_usesSharedUserStyle)
        return protect(m_styleResolver.document().styleScope())->resolver().ruleSets().userStyle();
    return m_userStyle.get();
}

RuleSet* ScopeRuleSets::styleForDeclarationOrigin(DeclarationOrigin origin)
{
    switch (origin) {
    case DeclarationOrigin::Author:
        return m_authorStyle.get();

    case DeclarationOrigin::User:
        return userStyle();

    case DeclarationOrigin::UserAgent:
        return userAgentMediaQueryStyle();
    }

    ASSERT_NOT_REACHED();
    return nullptr;
}

namespace {
struct CachedUserRuleSetEntry {
    Vector<const StyleSheetContents*> sheetPointers;
    Vector<unsigned> ruleCounts;
    Vector<uint64_t> textHashes;
    Ref<RuleSet> ruleSet;
};

static Vector<CachedUserRuleSetEntry>& userRuleSetCache()
{
    static NeverDestroyed<Vector<CachedUserRuleSetEntry>> cache;
    return cache.get();
}
}

void ScopeRuleSets::clearUserRuleSetCache()
{
    userRuleSetCache().clear();
}

void ScopeRuleSets::initializeUserStyle()
{
    CheckedRef extensionStyleSheets = protect(m_styleResolver.document())->extensionStyleSheets();
    auto& mediaQueryEvaluator = m_styleResolver.mediaQueryEvaluator();

    const auto& docUserSheets = extensionStyleSheets->documentUserStyleSheets();
    bool cacheable = !extensionStyleSheets->pageUserSheet()
        && extensionStyleSheets->injectedUserStyleSheets().isEmpty()
        && !docUserSheets.isEmpty()
        && docUserSheets.size() <= 4;

    Vector<const StyleSheetContents*> sheetPointers;
    Vector<unsigned> ruleCounts;
    Vector<uint64_t> textHashes;
    if (cacheable) {
        sheetPointers.reserveInitialCapacity(docUserSheets.size());
        ruleCounts.reserveInitialCapacity(docUserSheets.size());
        textHashes.reserveInitialCapacity(docUserSheets.size());
        for (auto& sheet : docUserSheets) {
            auto& contents = sheet->contents();
            if (!contents.isContentExtensionDisplayNoneSheet() || !contents.importRules().isEmpty() || !contents.layerRulesBeforeImportRules().isEmpty() || contents.isMutable()) {
                cacheable = false;
                break;
            }
            unsigned count = contents.ruleCount();
            // All cached sheets are content-extension display-none sheets (constant display:none !important
            // declaration). Hash every rule selector text in order; never cache arbitrary user stylesheets.
            uint64_t h = count;
            if (count > 2048) {
                cacheable = false;
                break;
            }
            if (count > 0) {
                if (auto cachedHash = contents.contentExtensionSelectorHash())
                    h = *cachedHash;
                else {
                    const auto& rules = contents.childRules();
                    for (const auto& rule : rules) {
                        if (rule->type() == StyleRuleType::Style)
                            h = (h * 1315423911ULL) ^ downcast<StyleRule>(rule.get()).selectorList().selectorsText().hash();
                        else {
                            cacheable = false;
                            break;
                        }
                    }
                    if (!cacheable)
                        break;
                    contents.setContentExtensionSelectorHash(h);
                }
                sheetPointers.append(nullptr);
            } else {
                const auto& rules = contents.childRules();
                if (rules.size() != 1 || rules[0]->type() != StyleRuleType::Style) {
                    cacheable = false;
                    break;
                }
                sheetPointers.append(&contents);
            }
            ruleCounts.append(count);
            textHashes.append(h);
        }
    }

    if (cacheable) {
        for (auto& entry : userRuleSetCache()) {
            if (entry.sheetPointers == sheetPointers && entry.ruleCounts == ruleCounts && entry.textHashes == textHashes) {
                m_userStyle = entry.ruleSet.copyRef();
                return;
            }
        }
    }

    auto userStyle = RuleSet::create();

    if (RefPtr pageUserSheet = extensionStyleSheets->pageUserSheet()) {
        RuleSetBuilder builder(userStyle, mediaQueryEvaluator, &m_styleResolver);
        builder.addRulesFromSheet(protect(pageUserSheet->contents()));
    }

#if ENABLE(APP_BOUND_DOMAINS)
    RefPtr page = m_styleResolver.document().page();
    RefPtr localMainFrame = page ? dynamicDowncast<LocalFrame>(page->mainFrame()) : nullptr;
    if (!extensionStyleSheets->injectedUserStyleSheets().isEmpty() && page && localMainFrame && localMainFrame->loader().client().shouldEnableInAppBrowserPrivacyProtections())
        protect(m_styleResolver.document())->addConsoleMessage(MessageSource::Security, MessageLevel::Warning, "Ignoring user style sheet for non-app bound domain."_s);
    else {
        collectRulesFromUserStyleSheets(extensionStyleSheets->injectedUserStyleSheets(), userStyle, mediaQueryEvaluator);
        if (page && localMainFrame && !extensionStyleSheets->injectedUserStyleSheets().isEmpty())
            localMainFrame->loader().client().notifyPageOfAppBoundBehavior();
    }
#else
    collectRulesFromUserStyleSheets(extensionStyleSheets->injectedUserStyleSheets(), userStyle, mediaQueryEvaluator);
#endif
    collectRulesFromUserStyleSheets(docUserSheets, userStyle, mediaQueryEvaluator);

    if (cacheable
        && userStyle->ruleCount() > 0
        && userStyle->pageRules().isEmpty()
        && !userStyle->hasViewportDependentMediaQueries()
        && !userStyle->hasContainerQueries()
        && !userStyle->hasScopeRules()) {
        auto& cache = userRuleSetCache();
        if (cache.size() >= 4)
            cache.removeAt(0);
        cache.append(CachedUserRuleSetEntry { WTF::move(sheetPointers), WTF::move(ruleCounts), WTF::move(textHashes), userStyle.copyRef() });
    }

    if (userStyle->ruleCount() > 0 || userStyle->pageRules().size() > 0)
        m_userStyle = WTF::move(userStyle);
}

void ScopeRuleSets::collectRulesFromUserStyleSheets(const Vector<Ref<CSSStyleSheet>>& userSheets, RuleSet& userStyle, const MQ::MediaQueryEvaluator& mediaQueryEvaluator)
{
    RuleSetBuilder builder(userStyle, mediaQueryEvaluator, &m_styleResolver);
    for (auto& sheet : userSheets) {
        ASSERT(sheet->contents().isUserStyleSheet());
        builder.addRulesFromSheet(protect(sheet->contents()));
    }
}

void ScopeRuleSets::resetAuthorStyle()
{
    m_isAuthorStyleDefined = true;
    m_authorStyle = RuleSet::create();
}

void ScopeRuleSets::resetUserAgentMediaQueryStyle()
{
    m_userAgentMediaQueryStyle = nullptr;
}

bool ScopeRuleSets::hasViewportDependentMediaQueries() const
{
    if (m_authorStyle->hasViewportDependentMediaQueries())
        return true;
    if (m_userStyle && m_userStyle->hasViewportDependentMediaQueries())
        return true;
    if (m_userAgentMediaQueryStyle && m_userAgentMediaQueryStyle->hasViewportDependentMediaQueries())
        return true;

    return false;
}

bool ScopeRuleSets::hasContainerQueries() const
{
    if (m_authorStyle->hasContainerQueries())
        return true;
    if (m_userStyle && m_userStyle->hasContainerQueries())
        return true;
    if (m_userAgentMediaQueryStyle && m_userAgentMediaQueryStyle->hasContainerQueries())
        return true;

    return false;
}

bool ScopeRuleSets::hasScopeRules() const
{
    if (m_authorStyle->hasScopeRules())
        return true;
    if (m_userStyle && m_userStyle->hasScopeRules())
        return true;
    if (m_userAgentMediaQueryStyle && m_userAgentMediaQueryStyle->hasScopeRules())
        return true;

    return false;
}

RefPtr<StyleRuleViewTransition> ScopeRuleSets::viewTransitionRule() const
{
    if (auto viewTransitionRule = m_authorStyle->viewTransitionRule())
        return viewTransitionRule;
    if (m_userStyle && m_userStyle->viewTransitionRule())
        return m_userStyle->viewTransitionRule();
    if (m_userAgentMediaQueryStyle && m_userAgentMediaQueryStyle->viewTransitionRule())
        return m_userAgentMediaQueryStyle->viewTransitionRule();
    return nullptr;
}

std::optional<DynamicMediaQueryEvaluationChanges> ScopeRuleSets::evaluateDynamicMediaQueryRules(const MQ::MediaQueryEvaluator& evaluator)
{
    std::optional<DynamicMediaQueryEvaluationChanges> evaluationChanges;

    auto evaluate = [&](auto* ruleSet) {
        if (!ruleSet)
            return;
        if (auto changes = ruleSet->evaluateDynamicMediaQueryRules(evaluator)) {
            if (evaluationChanges)
                evaluationChanges->append(WTF::move(*changes));
            else
                evaluationChanges = changes;
        }
    };

    evaluate(&authorStyle());
    evaluate(userStyle());
    evaluate(userAgentMediaQueryStyle());

    return evaluationChanges;
}

void ScopeRuleSets::appendAuthorStyleSheets(std::span<const Ref<CSSStyleSheet>> styleSheets, MQ::MediaQueryEvaluator* mediaQueryEvaluator, InspectorCSSOMWrappers& inspectorCSSOMWrappers)
{
    RuleSetBuilder builder(*m_authorStyle, *mediaQueryEvaluator, &m_styleResolver, RuleSetBuilder::ShrinkToFit::Enable);

    RefPtr<CSSStyleSheet> previous;
    for (auto& cssSheet : styleSheets) {
        ASSERT(!cssSheet->disabled());
        // In some cases, we have many identical <style> tags. To avoid pathological behavior, we check the one-previous <style> and skip adding a new one when
        // the content is exact same to the previous one.
        if (previous) {
            if (&previous->contents() == &cssSheet->contents() && previous->mediaQueries().isEmpty() && cssSheet->mediaQueries().isEmpty()) {
                inspectorCSSOMWrappers.collectFromStyleSheetIfNeeded(cssSheet);
                continue;
            }
        }

        builder.addRulesFromSheet(protect(cssSheet->contents()), cssSheet->mediaQueries());
        inspectorCSSOMWrappers.collectFromStyleSheetIfNeeded(cssSheet);
        previous = cssSheet.ptr();
    }

    collectFeatures();
}

#if PLATFORM(WPE)
// A content blocker's user style has thousands of rules that each name one class or id. Copying
// their id and class rule tables into the merged features costs an allocation per name, for every
// scope that shares the user style and again whenever an author sheet is appended. Those two
// tables therefore stay in the user style, and idInvalidationRuleSets(), classInvalidationRuleSets()
// and ClassChangeInvalidation read them there. WPE_LAYERED_USER_STYLE_FEATURES=0 restores the copy.
static bool layeredUserStyleFeatures()
{
    static const bool enabled = [] {
        const char* value = getenv("WPE_LAYERED_USER_STYLE_FEATURES");
        return !value || *value != '0';
    }();
    return enabled;
}

// Everything RuleFeatureSet::add() merges, except idRules and classRules.
static void addExceptIdAndClassRules(RuleFeatureSet& features, const RuleFeatureSet& other)
{
    features.idsInRules.addAll(other.idsInRules);
    features.idsMatchingAncestorsInRules.addAll(other.idsMatchingAncestorsInRules);
    features.attributeLowercaseLocalNamesInRules.addAll(other.attributeLowercaseLocalNamesInRules);
    features.attributeLocalNamesInRules.addAll(other.attributeLocalNamesInRules);

    auto addMap = [&](auto& map, auto& otherMap) {
        for (auto& keyValuePair : otherMap) {
            map.ensure(keyValuePair.key, [] {
                return makeUnique<std::decay_t<decltype(*keyValuePair.value)>>();
            }).iterator->value->appendVector(*keyValuePair.value);
        }
    };

    features.classesAffectingHost.addAll(other.classesAffectingHost);

    addMap(features.attributeRules, other.attributeRules);
    features.attributesAffectingHost.addAll(other.attributesAffectingHost);

    addMap(features.pseudoClassRules, other.pseudoClassRules);
    features.pseudoClassesAffectingHost.addAll(other.pseudoClassesAffectingHost);
    features.pseudoClasses.addAll(other.pseudoClasses);

    addMap(features.hasPseudoClassRules, other.hasPseudoClassRules);

    for (size_t i = 0; i < features.usedRelations.size(); ++i)
        features.usedRelations[i] = features.usedRelations[i] || other.usedRelations[i];

    features.usesFirstLineRules = features.usesFirstLineRules || other.usesFirstLineRules;
    features.usesFirstLetterRules = features.usesFirstLetterRules || other.usesFirstLetterRules;
    features.hasStartingStyleRules = features.hasStartingStyleRules || other.hasStartingStyleRules;
    features.usesHasPseudoClass = features.usesHasPseudoClass || other.usesHasPseudoClass;
}

// The user style features whose id and class rules are not part of the merged features.
static const RuleFeatureSet* layeredUserFeatures(const ScopeRuleSets& ruleSets)
{
    if (!layeredUserStyleFeatures())
        return nullptr;
    auto* userStyle = ruleSets.userStyle();
    return userStyle ? &userStyle->features() : nullptr;
}
#endif

void ScopeRuleSets::collectFeatures() const
{
    RELEASE_ASSERT(isMainThread());
    RELEASE_ASSERT(!m_isInvalidatingStyleWithRuleSets);

    m_features.clear();
    if (UserAgentStyle::defaultStyle)
        m_features.add(UserAgentStyle::defaultStyle->features());
    m_defaultStyleVersionOnFeatureCollection = UserAgentStyle::defaultStyleVersion;

    if (RefPtr userAgentMediaQueryStyle = this->userAgentMediaQueryStyle())
        m_features.add(userAgentMediaQueryStyle->features());

    if (m_authorStyle)
        m_features.add(m_authorStyle->features());
    if (RefPtr userStyle = this->userStyle()) {
#if PLATFORM(WPE)
        if (layeredUserStyleFeatures())
            addExceptIdAndClassRules(m_features, userStyle->features());
        else
#endif
            m_features.add(userStyle->features());
    }

    m_idInvalidationRuleSets.clear();
    m_classInvalidationRuleSets.clear();
    m_attributeInvalidationRuleSets.clear();
    m_pseudoClassInvalidationRuleSets.clear();
    m_hasPseudoClassInvalidationRuleSets.clear();

    m_customPropertyNamesInStyleContainerQueries = std::nullopt;

    m_cachedSelectorsForStyleAttribute = std::nullopt;

    m_features.shrinkToFit();
}

// Classifies a :has() argument for sibling-combinator invalidation. Recurses into logical
// :is()/:where()/:not()/:has(); other pseudo-classes are leaf "non-logical" pseudos.
struct HasArgumentSiblingInfo {
    bool hasSiblingCombinator { false }; // + or ~
    bool hasPositionalPseudo { false }; // :nth-child(), :first-child, ... (sibling-relative)
    bool hasNonLogicalPseudo { false }; // any non-logical pseudo-class (positional, stateful, etc.)

    OptionSet<HasArgumentProperty> LEGACY_NODELETE properties() const
    {
        OptionSet<HasArgumentProperty> result;
        if (hasSiblingCombinator || hasPositionalPseudo)
            result.add(HasArgumentProperty::OrderSensitive);
        if (hasSiblingCombinator && !hasNonLogicalPseudo)
            result.add(HasArgumentProperty::StructuralSibling);
        return result;
    }
};

static void LEGACY_NODELETE scanHasArgument(const CSSSelector& complexSelector, HasArgumentSiblingInfo& info)
{
    for (const CSSSelector* simpleSelector = &complexSelector; simpleSelector; simpleSelector = simpleSelector->precedingInComplexSelector()) {
        auto relation = simpleSelector->relation();
        if (relation == CSSSelector::Relation::DirectAdjacent || relation == CSSSelector::Relation::IndirectAdjacent)
            info.hasSiblingCombinator = true;
        if (simpleSelector->match() == CSSSelector::Match::PseudoClass && !isLogicalCombinationPseudoClass(simpleSelector->pseudoClass())) {
            info.hasNonLogicalPseudo = true;
            if (pseudoClassIsRelativeToSiblings(simpleSelector->pseudoClass()))
                info.hasPositionalPseudo = true;
        }
        if (const CSSSelectorList* selectorList = simpleSelector->selectorList()) {
            for (const auto& subSelector : *selectorList)
                scanHasArgument(subSelector, info);
        }
    }
}

static OptionSet<HasArgumentProperty> LEGACY_NODELETE hasArgumentProperties(const CSSSelectorList& argument)
{
    HasArgumentSiblingInfo info;
    for (const auto& complexSelector : argument)
        scanHasArgument(complexSelector, info);
    return info.properties();
}

static Vector<InvalidationRuleSet> buildInvalidationRuleSets(const RuleFeatureVector& features)
{
    struct RuleSetKey {
        MatchElement matchElement;
        IsNegation isNegation;
        const CSSSelectorList* invalidationSelector { nullptr };
        const CSSSelectorList* scopeSelector { nullptr };

        unsigned LEGACY_NODELETE hash() const
        {
            Hasher hasher;
            add(hasher, matchElement.relation, matchElement.hasRelation, isNegation);
            if (invalidationSelector)
                add(hasher, *invalidationSelector);
            if (scopeSelector)
                add(hasher, *scopeSelector);
            return hasher.hash();
        }
        bool operator==(const RuleSetKey& other) const
        {
            return matchElement == other.matchElement
                && isNegation == other.isNegation
                && arePointingToEqualData(invalidationSelector, other.invalidationSelector)
                && arePointingToEqualData(scopeSelector, other.scopeSelector);
        }
    };

    HashMap<GenericHashKey<RuleSetKey>, RefPtr<RuleSet>> ruleSetMap;

    for (auto& feature : features) {
        auto key = GenericHashKey<RuleSetKey> { { feature.matchElement, feature.isNegation, &feature.invalidationSelector, &feature.scopeSelector } };

        auto& ruleSet = ruleSetMap.ensure(key, [] {
            return RuleSet::create();
        }).iterator->value;

        ruleSet->addRule(protect(*feature.styleRule), feature.selectorIndex, feature.selectorListIndex);
    }

    return WTF::map(ruleSetMap, [](auto& entry) {
        auto& key = entry.key.key();
        entry.value->shrinkToFit();
        auto invalidationSelector = [&] {
            if (!key.invalidationSelector->isEmpty() && !key.scopeSelector->isEmpty())
                return CSSSelectorParser::makeHasArgumentWithScope(key.invalidationSelector->first(), key.scopeSelector->first());
            if (!key.invalidationSelector->isEmpty())
                return CSSSelectorList { *key.invalidationSelector };
            return CSSSelectorList { };
        }();
        // Null scopeSelector means scope-breaking; otherwise wrap a copy so it outlives this cache.
        RefPtr<const RefCountedCSSSelectorList> scopeSelector;
        if (!key.scopeSelector->isEmpty())
            scopeSelector = RefCountedCSSSelectorList::create(CSSSelectorList { *key.scopeSelector });
        return InvalidationRuleSet {
            WTF::move(entry.value),
            WTF::move(invalidationSelector),
            key.matchElement,
            key.isNegation,
            hasArgumentProperties(*key.invalidationSelector),
            WTF::move(scopeSelector)
        };
    });
}

// moreRuleFeatures holds rule features that were left out of ruleFeatures; they follow it, as they
// would if both had been merged.
template<typename KeyType, typename Hash, typename HashTraits>
static Vector<InvalidationRuleSet>* ensureInvalidationRuleSets(const KeyType& key, HashMap<KeyType, std::unique_ptr<Vector<InvalidationRuleSet>>, Hash, HashTraits>& ruleSetMap, const HashMap<KeyType, std::unique_ptr<RuleFeatureVector>, Hash, HashTraits>& ruleFeatures, const HashMap<KeyType, std::unique_ptr<RuleFeatureVector>, Hash, HashTraits>* moreRuleFeatures = nullptr)
{
    return ruleSetMap.ensure(key, [&] () -> std::unique_ptr<Vector<InvalidationRuleSet>> {
        auto* features = ruleFeatures.get(key);
        auto* moreFeatures = moreRuleFeatures ? moreRuleFeatures->get(key) : nullptr;
        if (!features && !moreFeatures)
            return nullptr;
        if (!moreFeatures)
            return makeUnique<Vector<InvalidationRuleSet>>(buildInvalidationRuleSets(*features));
        if (!features)
            return makeUnique<Vector<InvalidationRuleSet>>(buildInvalidationRuleSets(*moreFeatures));

        RuleFeatureVector allFeatures;
        allFeatures.appendVector(*features);
        allFeatures.appendVector(*moreFeatures);
        return makeUnique<Vector<InvalidationRuleSet>>(buildInvalidationRuleSets(allFeatures));
    }).iterator->value.get();
}

const Vector<InvalidationRuleSet>* ScopeRuleSets::idInvalidationRuleSets(const AtomString& id) const
{
#if PLATFORM(WPE)
    if (auto* userFeatures = layeredUserFeatures(*this))
        return ensureInvalidationRuleSets(id, m_idInvalidationRuleSets, m_features.idRules, &userFeatures->idRules);
#endif
    return ensureInvalidationRuleSets(id, m_idInvalidationRuleSets, m_features.idRules);
}

const Vector<InvalidationRuleSet>* ScopeRuleSets::classInvalidationRuleSets(const AtomString& className) const
{
#if PLATFORM(WPE)
    if (auto* userFeatures = layeredUserFeatures(*this))
        return ensureInvalidationRuleSets(className, m_classInvalidationRuleSets, m_features.classRules, &userFeatures->classRules);
#endif
    return ensureInvalidationRuleSets(className, m_classInvalidationRuleSets, m_features.classRules);
}

const Vector<InvalidationRuleSet>* ScopeRuleSets::attributeInvalidationRuleSets(const AtomString& attributeName) const
{
    return ensureInvalidationRuleSets(attributeName, m_attributeInvalidationRuleSets, m_features.attributeRules);
}

const Vector<InvalidationRuleSet>* ScopeRuleSets::pseudoClassInvalidationRuleSets(const PseudoClassInvalidationKey& pseudoClassKey) const
{
    return ensureInvalidationRuleSets(pseudoClassKey, m_pseudoClassInvalidationRuleSets, m_features.pseudoClassRules);
}

const Vector<InvalidationRuleSet>* ScopeRuleSets::hasPseudoClassInvalidationRuleSets(const PseudoClassInvalidationKey& key) const
{
    return ensureInvalidationRuleSets(key, m_hasPseudoClassInvalidationRuleSets, m_features.hasPseudoClassRules);
}

const HashSet<AtomString>& ScopeRuleSets::customPropertyNamesInStyleContainerQueries() const
{
    if (!m_customPropertyNamesInStyleContainerQueries) {
        HashSet<AtomString> propertyNames;

        auto collectPropertyNames = [&](auto* ruleSet) {
            if (!ruleSet)
                return;
            for (auto rule : ruleSet->containerQueryRules()) {
                for (const auto& condition : rule->containerQuery()) {
                    traverseFeatures(condition.condition, [&](auto& containerFeature) {
                        CQ::collectCustomPropertyNames(containerFeature, propertyNames);
                    });
                }
            }
        };

        collectPropertyNames(&authorStyle());
        collectPropertyNames(userStyle());

        m_customPropertyNamesInStyleContainerQueries = propertyNames;
    }
    return *m_customPropertyNamesInStyleContainerQueries;
}

SelectorsForStyleAttribute ScopeRuleSets::selectorsForStyleAttribute() const
{
    auto compute = [&] {
        auto* ruleSets = attributeInvalidationRuleSets(HTMLNames::styleAttr->localName());
        if (!ruleSets)
            return SelectorsForStyleAttribute::None;
        for (auto& ruleSet : *ruleSets) {
            if (ruleSet.matchElement.relation != MatchElement::Relation::Subject)
                return SelectorsForStyleAttribute::NonSubjectPosition;
        }
        return SelectorsForStyleAttribute::SubjectPositionOnly;
    };

    if (!m_cachedSelectorsForStyleAttribute)
        m_cachedSelectorsForStyleAttribute = compute();

    return *m_cachedSelectorsForStyleAttribute;
}

bool ScopeRuleSets::hasMatchingUserOrAuthorStyle(NOESCAPE const WTF::Function<bool(RuleSet&)>& predicate)
{
    if (m_authorStyle && predicate(protect(*m_authorStyle)))
        return true;

    if (RefPtr userStyle = this->userStyle(); userStyle && predicate(*userStyle))
        return true;

    return false;
}

} // namespace Style
} // namespace WebCore
