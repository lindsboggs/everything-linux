// SPDX-License-Identifier: GPL-3.0-or-later
// Query-local compiler/evaluator. Included here to reuse Kerything's size/date
// parsers, SIMD NameTerm and parent-link PathPlan; no persistent search index.
namespace {
bool nonAscii(std::string_view s) {
    return std::any_of(s.begin(), s.end(), [](unsigned char c) { return c >= 128; });
}
std::string normalizedText(std::string_view s, const IC::SearchOptions &o) {
    if (!nonAscii(s))
        return o.matchCase ? std::string(s) : folded(s);
    auto q = QString::fromUtf8(s.data(), s.size());
    if (o.ignoreAccents) {
        auto decomposed = q.normalized(QString::NormalizationForm_D);
        q.clear();
        for (QChar c : decomposed)
            if (c.category() != QChar::Mark_NonSpacing && c.category() != QChar::Mark_SpacingCombining &&
                c.category() != QChar::Mark_Enclosing)
                q += c;
    }
    if (!o.matchCase)
        q = q.toCaseFolded();
    return q.toStdString();
}
// Basename glob: all stars have identical semantics because names contain no
// separators. One saved backtrack point is sufficient; pathname globs use RE2.
bool nameGlob(std::string_view name, std::string_view pattern, bool sensitive) {
    if (pattern.front() == '*' && pattern.find_first_of("*?", 1) == std::string_view::npos) {
        auto suffix = pattern.substr(1);
        return name.size() >= suffix.size() &&
               (sensitive ? name.substr(name.size() - suffix.size()) == suffix
                          : compareNames(name.substr(name.size() - suffix.size()), suffix) == 0);
    }
    std::size_t n = 0, p = 0, star = std::string_view::npos, retry = 0;
    while (n < name.size()) {
        if (p < pattern.size() && (pattern[p] == '?' || (sensitive ? name[n] == pattern[p]
                                                                   : lower(name[n]) == lower(pattern[p])))) {
            ++n;
            ++p;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            retry = n;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            n = ++retry;
        } else
            return false;
    }
    while (p < pattern.size() && pattern[p] == '*')
        ++p;
    return p == pattern.size();
}
bool nameContainsAny(std::string_view name, const std::vector<const NameTerm *> &terms) {
    for (auto *term : terms)
        if (term->matches(name))
            return true;
    return false;
}
// Integer function values: N, =N, >N, >=N, <N, <=N, N..M, N-M, ..M, N..
bool parseNumberFilter(std::string_view v, IC::ParsedSearchQuery::UInt64Range &out) {
    out = {};
    auto number = [](std::string_view text, std::optional<quint64> &value) {
        quint64 n = 0;
        if (!parseUnsignedDecimal(text, n))
            return false;
        value = n;
        return true;
    };
    for (std::string_view separator : {"..", "-"})
        if (auto at = v.find(separator); at != std::string_view::npos) {
            auto low = v.substr(0, at), high = v.substr(at + separator.size());
            if ((low.empty() && high.empty()) || (!low.empty() && !number(low, out.min)) ||
                (!high.empty() && !number(high, out.max)))
                return false;
            return !(out.min && out.max && *out.min > *out.max);
        }
    std::optional<quint64> n;
    if (v.starts_with(">=") && number(v.substr(2), n))
        out.min = n;
    else if (v.starts_with("<=") && number(v.substr(2), n))
        out.max = n;
    else if (v.starts_with('>') && number(v.substr(1), n) && *n != std::numeric_limits<quint64>::max())
        out.min = *n + 1;
    else if (v.starts_with('<') && number(v.substr(1), n) && *n != 0)
        out.max = *n - 1;
    else if (number(v.starts_with('=') ? v.substr(1) : v, n))
        out.min = out.max = n;
    else
        return false;
    return true;
}
bool inRange(quint64 value, const IC::ParsedSearchQuery::UInt64Range &range) {
    return (!range.min || value >= *range.min) && (!range.max || value <= *range.max);
}
// Characters (Unicode code points) of a UTF-8 name. Each byte of an invalid
// sequence (stray continuation byte, truncated or overlong sequence, surrogate)
// counts as one character, exactly as liveUpdateNameFromBytes() decodes it.
std::size_t nameLength(std::string_view name) {
    const auto *p = reinterpret_cast<const unsigned char *>(name.data());
    const std::size_t size = name.size();
    std::size_t count = 0;
    for (std::size_t i = 0; i < size; ++count) {
        const unsigned char c = p[i];
        if (c < 0x80) {
            ++i;
            continue;
        }
        const int len = (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
        bool ok = len != 0 && i + std::size_t(len) <= size;
        char32_t cp = ok ? char32_t(c & (0x7F >> len)) : 0;
        for (int k = 1; ok && k < len; ++k) {
            const unsigned char cc = p[i + std::size_t(k)];
            if ((cc & 0xC0) != 0x80)
                ok = false;
            else
                cp = (cp << 6) | (cc & 0x3F);
        }
        if (ok && ((len == 3 && (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF))) ||
                   (len == 4 && (cp < 0x10000 || cp > 0x10FFFF))))
            ok = false;
        i += ok ? std::size_t(len) : 1;
    }
    return count;
}
// Path components below the device root, as getFullPath() builds them:
// top-level entries are depth 1, the root itself is 0. A broken parent chain
// or a cycle has no depth.
std::optional<quint64> recordDepth(const IC::DeviceIndex &d, uint32_t row) {
    const auto &records = *d.fileRecords.values;
    quint64 depth = 0;
    ParentWalkGuard guard(row, records.size());
    for (auto cur = row;;) {
        if (cur >= records.size())
            return std::nullopt;
        const auto &r = records[cur];
        if (r.flags & InvalidFlag)
            return std::nullopt;
        if (r.flags & RootFlag)
            return depth;
        auto n = d.recordName(cur);
        if (!n.empty() && n != "." && n != ".." && n != "/")
            ++depth;
        if (r.flags & AnchorFlag || r.parentRecordIdx == NoParent)
            return depth;
        cur = r.parentRecordIdx;
        if (!guard.advance(cur))
            return std::nullopt;
    }
}
bool sameText(std::string_view a, std::string_view b, bool sensitive) {
    return a.size() == b.size() && (sensitive ? a == b : compareNames(a, b) == 0);
}
struct SearchProgram {
    enum Kind {
        Text, Extension, Size, Modified, Created, File, Folder, Parent, Duplicate, Content, True,
        Attributes, Length, Depth, WholeName, StartWith, EndWith
    };
    struct Leaf {
        Kind kind = Text;
        IC::SearchOptions options;
        std::string value, basenameGlob;
        std::vector<std::string> extensions, extensionGlobs;
        IC::ParsedSearchQuery::UInt64Range size, number;
        quint8 attributes = 0;
        IC::ParsedSearchQuery::Int64HalfOpenRange date;
        std::unique_ptr<NameTerm> name;
        std::unique_ptr<re2::RE2> regex;
        bool path = false, wildcard = false, inverse = false, unicode = false, hasQuestion = false;
        int duplicateOrder = 0;
        std::shared_ptr<uint8_t[]> duplicates;
        std::shared_ptr<uint8_t[]> contentResults;
        std::vector<std::unique_ptr<PathPlan>> plans;
        std::vector<std::unordered_set<uint64_t>> parents;
    };
    struct Node {
        enum Op { Term, And, Or, Not } op;
        int left, right = -1;
    };
    std::vector<Leaf> leaves;
    std::vector<Node> nodes;
    using Clause = std::vector<std::pair<int, bool>>;
    std::vector<Clause> conjunction;
    std::vector<std::vector<const NameTerm *>> clauseNames;
    QString error;
    std::optional<std::size_t> limit; // count:N, applied after sorting
    int root = -1;
    bool needsPath = false, hasContent = false, fastMetadata = false;
    bool dependsOnAncestors = false; // depth:/root: change when a parent folder moves
    int term(Leaf leaf) {
        int id = leaves.size();
        leaves.push_back(std::move(leaf));
        nodes.push_back({Node::Term, id});
        return nodes.size() - 1;
    }
    int combine(Node::Op op, int a, int b = -1) {
        nodes.push_back({op, a, b});
        return nodes.size() - 1;
    }
    static bool extensionMatches(const Leaf &l, std::string_view name) {
        auto dot = name.rfind('.');
        auto ext = dot == std::string_view::npos ? std::string_view() : name.substr(dot + 1);
        auto found = std::lower_bound(l.extensions.begin(), l.extensions.end(), ext,
                                      [](const auto &e, auto value) { return compareNames(e, value) < 0; });
        if (found != l.extensions.end() && compareNames(*found, ext) == 0)
            return true;
        return !ext.empty() && std::any_of(l.extensionGlobs.begin(), l.extensionGlobs.end(), [&](const auto &glob) {
                   return nameGlob(ext, glob, false);
               });
    }
    // wfn:, startwith:, endwith: on an already normalized (or plain ASCII) subject.
    static bool affixMatches(const Leaf &l, std::string_view subject) {
        const auto &v = l.value;
        const bool sensitive = l.options.matchCase;
        if (l.kind == WholeName)
            return sameText(subject, v, sensitive);
        if (subject.size() < v.size())
            return false;
        return sameText(l.kind == StartWith ? subject.substr(0, v.size()) : subject.substr(subject.size() - v.size()),
                        v, sensitive);
    }
    // Leaves decided by the record alone; nullopt for every other kind.
    static std::optional<bool> recordLeafMatches(const Leaf &l, const IC::DeviceIndex &d, uint32_t row,
                                                 quint8 flags, std::string_view name) {
        switch (l.kind) {
        case Attributes:
            return (flags & l.attributes) == l.attributes;
        case Length:
            return inRange(nameLength(name), l.number);
        case Depth: {
            auto depth = recordDepth(d, row);
            return depth && inRange(*depth, l.number);
        }
        case Extension:
            return !(flags & FileRecord_IsDir) && extensionMatches(l, name);
        default:
            return std::nullopt;
        }
    }
    struct Parser {
        SearchProgram &p;
        std::string_view text;
        std::size_t pos = 0;
        int depth = 0;
        bool spaces() {
            auto old = pos;
            while (pos < text.size() && std::isspace((unsigned char)text[pos]))
                ++pos;
            return old != pos;
        }
        bool end() const { return pos == text.size() || text[pos] == '>'; }
        int expression(IC::SearchOptions o) {
            spaces();
            int a = alternatives(o);
            while (true) {
                spaces();
                if (end())
                    break;
                auto before = pos;
                int b = alternatives(o);
                a = p.combine(Node::And, a, b);
                if (pos == before) {
                    p.error = "Invalid search expression";
                    break;
                }
            }
            return a;
        }
        int alternatives(IC::SearchOptions o) {
            int a = unary(o);
            while (true) {
                spaces();
                if (pos == text.size() || text[pos] != '|')
                    break;
                ++pos;
                spaces();
                a = p.combine(Node::Or, a, unary(o));
            }
            return a;
        }
        int unary(IC::SearchOptions o) {
            spaces();
            if (++depth > 128) {
                p.error = "Search nesting is too deep";
                --depth;
                return p.term(Leaf{.kind = True});
            }
            int result;
            if (pos < text.size() && text[pos] == '!') {
                ++pos;
                result = p.combine(Node::Not, unary(o));
            } else if (pos < text.size() && text[pos] == '<') {
                ++pos;
                result = expression(o);
                spaces();
                if (pos < text.size() && text[pos] == '>')
                    ++pos;
                else
                    p.error = "Missing > in search group";
            } else
                result = atom(o);
            --depth;
            return result;
        }
        int atom(IC::SearchOptions o) {
            if (end() || text[pos] == '|') {
                p.error = "Missing search term";
                return p.term(Leaf{.kind = True});
            }
            // Prefix modifiers bind to one atom or group, not the whole query.
            auto colon = text.find(':', pos);
            if (colon != std::string_view::npos) {
                auto prefix = folded(text.substr(pos, colon - pos));
                bool modifier = true;
                if (prefix == "case")
                    o.matchCase = true;
                else if (prefix == "nocase" || prefix == "no-case")
                    o.matchCase = false;
                else if (prefix == "path")
                    o.matchPath = true;
                else if (prefix == "nopath" || prefix == "no-path")
                    o.matchPath = false;
                else if (prefix == "ww" || prefix == "whole-words")
                    o.matchWholeWord = true;
                else if (prefix == "diacritics")
                    o.ignoreAccents = false;
                else if (prefix == "nodiacritics" || prefix == "no-diacritics")
                    o.ignoreAccents = true;
                else
                    modifier = false;
                if (modifier) {
                    pos = colon + 1;
                    if (end() || std::isspace((unsigned char)text[pos]) || text[pos] == '|') {
                        p.error = "Modifier needs a term or group";
                        return p.term(Leaf{.kind = True});
                    }
                    return unary(o);
                }
                if ((prefix == "file" || prefix == "files" || prefix == "folder" || prefix == "folders") &&
                    colon + 1 < text.size() && !std::isspace((unsigned char)text[colon + 1]) &&
                    text[colon + 1] != '|' && text[colon + 1] != '>') {
                    pos = colon + 1;
                    Leaf l;
                    l.kind = prefix == "file" || prefix == "files" ? File : Folder;
                    int a = p.term(std::move(l));
                    return p.combine(Node::And, a, unary(o));
                }
            }
            bool literalKey = text[pos] == '"';
            std::string token;
            bool quoted = false;
            while (pos < text.size()) {
                char c = text[pos];
                if (c == '\\' && pos + 1 < text.size() &&
                    (text[pos + 1] == '"' || (quoted && text[pos + 1] == '\\'))) {
                    token += text[pos + 1];
                    pos += 2;
                    continue;
                }
                if (c == '"') {
                    quoted = !quoted;
                    ++pos;
                    continue;
                }
                if (!quoted && (std::isspace((unsigned char)c) || c == '|' || c == '<' || c == '>')) {
                    // Comparisons belong to a function value, not a group.
                    static const std::unordered_set<std::string> comparable = {
                        "size:", "dm:", "dc:", "modified:", "created:", "datemodified:", "datecreated:",
                        "date-created:", "date-modified:", "len:", "depth:"};
                    if ((c == '<' || c == '>') && !token.empty() && token.back() == ':' &&
                        comparable.contains(folded(token))) {
                        token += c;
                        ++pos;
                        continue;
                    }
                    break;
                }
                token += c;
                ++pos;
            }
            if (quoted)
                p.error = "Missing closing quote";
            Leaf l;
            l.options = o;
            auto split = literalKey ? std::string::npos : token.find(':');
            auto key = split == std::string::npos ? std::string() : folded(token.substr(0, split));
            auto value = split == std::string::npos ? token : token.substr(split + 1);
            if (split != std::string::npos && value.empty()) {
                auto macro = o.macros.find(key);
                if (macro != o.macros.end()) {
                    if (depth > 32) {
                        p.error = "Recursive filter macro";
                        return p.term(Leaf{.kind = True});
                    }
                    Parser sub{p, macro->second, 0, depth};
                    int a = sub.expression(o);
                    if (sub.pos != sub.text.size())
                        p.error = "Invalid filter macro";
                    return a;
                }
            }
            if (key == "ext" || key == "extension") {
                l.kind = Extension;
                std::size_t start = 0;
                do {
                    auto end = value.find_first_of(";,", start);
                    auto e = folded(value.substr(start, end - start));
                    if (e.starts_with('.'))
                        e.erase(0, 1);
                    // ext:mp* / ext:jp?g use a glob; plain extensions stay a sorted lookup.
                    (e.find_first_of("*?") == std::string::npos ? l.extensions : l.extensionGlobs)
                        .push_back(std::move(e));
                    if (end == std::string::npos)
                        break;
                    start = end + 1;
                } while (true);
                std::sort(l.extensions.begin(), l.extensions.end());
            } else if (key == "size") {
                l.kind = Size;
                auto v = folded(value);
                if (v.starts_with("!=")) {
                    l.inverse = true;
                    v.erase(0, 2);
                    v.insert(0, "=");
                } else if (v.starts_with('!')) {
                    l.inverse = true;
                    v.erase(0, 1);
                }
                if (v.starts_with("=="))
                    v.erase(0, 1);
                if (!parseSizeFilter(v, l.size))
                    p.error = "Invalid size filter";
            } else if (key == "dm" || key == "modified" || key == "datemodified" || key == "date-modified" ||
                       key == "dc" || key == "created" || key == "datecreated" || key == "date-created") {
                l.kind = key == "dc" || key == "created" || key == "datecreated" || key == "date-created" ? Created
                                                                                                         : Modified;
                auto v = folded(value);
                if (v.starts_with("!=")) {
                    l.inverse = true;
                    v.erase(0, 2);
                } else if (v.starts_with('!')) {
                    l.inverse = true;
                    v.erase(0, 1);
                }
                if (v.starts_with("=="))
                    v.erase(0, 1);
                if (!parseModifiedFilter(v, l.date))
                    p.error = "Invalid date filter";
            } else if (key == "type" && (folded(value) == "file" || folded(value) == "files")) {
                l.kind = File;
            } else if (key == "type" && (folded(value) == "folder" || folded(value) == "folders")) {
                l.kind = Folder;
            } else if (key == "file" || key == "files")
                l.kind = File;
            else if (key == "folder" || key == "folders")
                l.kind = Folder;
            else if (key == "parent" || key == "infolder" || key == "nosubfolders") {
                l.kind = Parent;
                l.path = true;
            } else if (key == "attrib" || key == "attr" || key == "attributes") {
                l.kind = Attributes;
                for (unsigned char c : value) {
                    auto bit = lower(c) == 'd'   ? FileRecord_IsDir
                               : lower(c) == 'l' ? FileRecord_IsSymlink
                               : lower(c) == 'h' ? FileRecord_IsHidden
                               : lower(c) == 's' ? FileRecord_IsSystem
                               : lower(c) == 'r' ? FileRecord_IsReadOnly
                                                 : 0;
                    if (!bit) {
                        l.attributes = 0;
                        break;
                    }
                    l.attributes |= bit;
                }
                if (!l.attributes)
                    p.error = "Invalid attribute filter: use the letters d, l, h, s and r";
            } else if (key == "len") {
                l.kind = Length;
                if (!parseNumberFilter(value, l.number))
                    p.error = "Invalid len: filter";
            } else if (key == "depth") {
                l.kind = Depth;
                if (!parseNumberFilter(value, l.number))
                    p.error = "Invalid depth: filter";
            } else if (key == "root") {
                l.kind = Depth;
                l.number.min = l.number.max = 1;
                if (!value.empty())
                    p.error = "root: takes no value";
            } else if (key == "count") {
                l.kind = True;
                quint64 n = 0;
                if (!parseUnsignedDecimal(value, n))
                    p.error = "count: expects a number of results";
                else
                    p.limit = std::min<std::size_t>(p.limit.value_or(std::numeric_limits<std::size_t>::max()),
                                                    std::size_t(std::min<quint64>(n, std::numeric_limits<std::size_t>::max())));
            } else if (key == "wfn" || key == "whole" || key == "wholefilename") {
                // A wildcard term already matches the whole name.
                l.kind = value.find_first_of("*?") == std::string::npos ? WholeName : Text;
                if (value.empty())
                    p.error = "wfn: needs a file name";
            } else if (key == "startwith" || key == "endwith") {
                l.kind = key == "startwith" ? StartWith : EndWith;
                if (value.empty())
                    p.error = QString::fromStdString(key) + ": needs a value";
            } else if (key == "dupe" || key == "namedupe" || key == "sizedupe" || key == "dmdupe") {
                l.kind = Duplicate;
                auto v = folded(value);
                if (key == "sizedupe" || v == "size")
                    l.duplicateOrder = 1;
                else if (key == "dmdupe" || v == "dm" || v == "date-modified" || v == "date modified")
                    l.duplicateOrder = 2;
                else if (!v.empty() && v != "name")
                    p.error = "dupe: expects name, size, or dm";
            } else if (key == "content") {
                l.kind = Content;
                p.hasContent = true;
            } else if (key == "regex") {
                l.kind = Text;
                o.useRegex = true;
                l.options.useRegex = true;
            } else
                value = token;
            l.value = normalizedText(value, o);
            l.unicode = nonAscii(value);
            l.hasQuestion = value.find('?') != std::string::npos;
            if (l.kind == Parent) {
                l.value = normalizedText(QDir::cleanPath(QString::fromStdString(value)).toStdString(), o);
            }
            if (l.kind == WholeName || l.kind == StartWith || l.kind == EndWith)
                l.path = o.matchPath || value.find('/') != std::string::npos;
            if (l.kind == Text || l.kind == Content) {
                l.path = l.kind == Text && (o.matchPath || value.find('/') != std::string::npos);
                l.wildcard = !o.useRegex && l.kind == Text && value.find_first_of("*?") != std::string::npos;
                if (l.path && l.wildcard) {
                    auto slash = l.value.rfind('/');
                    if (slash != std::string::npos) {
                        auto basename = l.value.substr(slash + 1);
                        if (basename.find("**") == std::string::npos)
                            l.basenameGlob = std::move(basename);
                    }
                }
                if (l.kind == Text && value == "*.*" && !o.useRegex) {
                    l.kind = True;
                    l.path = false;
                } else if (o.useRegex || l.wildcard) {
                    auto patternOptions = o;
                    patternOptions.matchCase = true;
                    std::string pattern = o.useRegex ? normalizedText(value, patternOptions) : std::string();
                    if (l.wildcard)
                        for (std::size_t i = 0; i < l.value.size(); ++i) {
                            char c = l.value[i];
                            if (c == '*') {
                                if (i + 1 < l.value.size() && l.value[i + 1] == '*') {
                                    pattern += ".*";
                                    ++i;
                                } else
                                    pattern += "[^/]*";
                            } else if (c == '?')
                                pattern += "[^/]";
                            else {
                                if (std::string_view(".\\+()[]{}^$|").find(c) != std::string_view::npos)
                                    pattern += '\\';
                                pattern += c;
                            }
                        }
                    auto ro = regexOptions(o);
                    ro.set_dot_nl(true);
                    l.regex = std::make_unique<re2::RE2>(pattern, ro);
                    if (!l.regex->ok())
                        p.error = QString::fromStdString(l.regex->error());
                } else
                    l.name = std::make_unique<NameTerm>(l.value, o);
            }
            p.needsPath |= l.path;
            return p.term(std::move(l));
        }
    };
    SearchProgram(std::string_view text, const IC::SearchOptions &o) {
        if (o.useRegex) {
            Leaf l;
            l.options = o;
            l.value = std::string(text);
            l.path = o.matchPath;
            auto patternOptions = o;
            patternOptions.matchCase = true;
            l.regex = std::make_unique<re2::RE2>(normalizedText(l.value, patternOptions), regexOptions(o));
            if (!l.regex->ok())
                error = QString::fromStdString(l.regex->error());
            needsPath = l.path;
            root = term(std::move(l));
        } else {
            Parser parser{*this, text};
            root = parser.expression(o);
            if (parser.pos != text.size())
                error = "Unexpected > in search";
        }
        if (hasContent && o.searchContent) {
            auto hasConstraint = [&](auto &&self, int id) -> bool {
                auto &node = nodes[id];
                if (node.op == Node::Term)
                    return leaves[node.left].kind != Content && leaves[node.left].kind != True;
                if (node.op == Node::Not)
                    return self(self, node.left);
                return self(self, node.left) || self(self, node.right);
            };
            auto guarded = [&](auto &&self, int id, bool narrowed) -> bool {
                auto &node = nodes[id];
                if (node.op == Node::Term)
                    return leaves[node.left].kind != Content || narrowed;
                if (node.op == Node::Not)
                    return self(self, node.left, narrowed);
                bool left = narrowed, right = narrowed;
                if (node.op == Node::And) {
                    left |= hasConstraint(hasConstraint, node.right);
                    right |= hasConstraint(hasConstraint, node.left);
                }
                return self(self, node.left, left) && self(self, node.right, right);
            };
            if (!guarded(guarded, root, false))
                error = "content: needs an AND term to narrow the files";
        }
        dependsOnAncestors =
            std::any_of(leaves.begin(), leaves.end(), [](const auto &l) { return l.kind == Depth; });
        fastMetadata = std::all_of(leaves.begin(), leaves.end(), [](const auto &l) {
            return !l.path && !l.options.ignoreAccents && !l.unicode && !l.options.matchWholeWord &&
                   l.kind != Parent && l.kind != Content && l.kind != Duplicate && (!l.regex || l.wildcard);
        });
        if (fastMetadata) {
            bool overflow = false;
            auto compile = [&](auto &&self, int id, bool negative) -> std::vector<Clause> {
                const auto &node = nodes[id];
                if (node.op == Node::Term)
                    return {{{node.left, negative}}};
                if (node.op == Node::Not)
                    return self(self, node.left, !negative);
                auto a = self(self, node.left, negative), b = self(self, node.right, negative);
                bool isAnd = (node.op == Node::And) != negative;
                if (isAnd) {
                    a.insert(a.end(), b.begin(), b.end());
                    if (a.size() > 64)
                        overflow = true;
                    return a;
                }
                if (a.size() * b.size() > 64) {
                    overflow = true;
                    return {};
                }
                std::vector<Clause> result;
                for (auto &x : a)
                    for (auto &y : b) {
                        auto c = x;
                        c.insert(c.end(), y.begin(), y.end());
                        result.push_back(std::move(c));
                    }
                return result;
            };
            conjunction = compile(compile, root, false);
            if (overflow)
                conjunction.clear();
            // Try selective metadata/long literals before broad one-letter
            // clauses. Boolean order has no side effects in this fast plan.
            auto score = [&](const Clause &clause) {
                std::size_t value = 100;
                for (auto [id, negative] : clause) {
                    const auto &l = leaves[id];
                    auto estimate = negative         ? 0
                                    : l.kind == Text ? std::min<std::size_t>(l.value.size(), 32)
                                                     : 40;
                    value = std::min(value, estimate);
                }
                return value;
            };
            std::stable_sort(conjunction.begin(), conjunction.end(),
                             [&](const auto &a, const auto &b) { return score(a) > score(b); });
            for (auto &clause : conjunction) {
                std::vector<const NameTerm *> terms;
                bool eligible = true;
                std::optional<bool> sensitive;
                for (auto [id, negative] : clause) {
                    auto &l = leaves[id];
                    if (negative || l.kind != Text || l.wildcard || l.value.empty() ||
                        (sensitive && *sensitive != l.options.matchCase)) {
                        eligible = false;
                        break;
                    }
                    sensitive = l.options.matchCase;
                    terms.push_back(l.name.get());
                }
                clauseNames.push_back(eligible ? std::move(terms) : std::vector<const NameTerm *>{});
            }
        }
    }
    bool matchesMetadata(const IC::DeviceIndex &d, uint32_t row) const {
        const auto &r = (*d.fileRecords.values)[row];
        std::string_view name(d.nameData(r.nameOffset), d.fileRecords.nameLengthAt(row));
        auto predicate = [&](int id) -> unsigned {
            const auto &l = leaves[id];
            if (auto decided = recordLeafMatches(l, d, row, r.flags, name))
                return *decided ? 2 : 1;
            bool match = false;
            switch (l.kind) {
            case True:
                match = true;
                break;
            case WholeName:
            case StartWith:
            case EndWith:
                match = affixMatches(l, name);
                break;
            case File:
                match = !(r.flags & FileRecord_IsDir);
                break;
            case Folder:
                match = r.flags & FileRecord_IsDir;
                break;
            case Text:
                if (l.wildcard)
                    match = (!l.hasQuestion || !nonAscii(name))
                                ? nameGlob(name, l.value, l.options.matchCase)
                                : re2::RE2::FullMatch(re2::StringPiece(name.data(), name.size()), *l.regex);
                else
                    match = l.name->matches(name);
                break;
            case Size:
                match = !(r.flags & FileRecord_IsDir) &&
                        (((!l.size.min || r.size >= *l.size.min) && (!l.size.max || r.size <= *l.size.max)) !=
                         l.inverse);
                break;
            case Modified:
            case Created: {
                auto value =
                    l.kind == Created ? qint64(r.creationTime) : d.fileRecords.modificationTimeAt(row);
                match = value != 0 && (((!l.date.minInclusive || value >= *l.date.minInclusive) &&
                                        (!l.date.maxExclusive || value < *l.date.maxExclusive)) != l.inverse);
                break;
            }
            default:
                break;
            }
            return match ? 2 : 1;
        };
        if (!conjunction.empty()) {
            for (std::size_t i = 0; i < conjunction.size(); ++i) {
                auto &terms = clauseNames[i];
                if (!terms.empty()) {
                    if (!nameContainsAny(name, terms))
                        return false;
                    continue;
                }
                bool found = false;
                for (auto [id, negative] : conjunction[i])
                    if (bool(predicate(id) & 2) != negative) {
                        found = true;
                        break;
                    }
                if (!found)
                    return false;
            }
            return true;
        }
        return evaluate(root, predicate) & 2;
    }
    // Values are sets of possible Boolean outcomes: false=1, true=2, unknown=3.
    // The candidate pass treats content as unknown even under NOT and OR. Thus
    // no file is opened until all the non-content constraints permit a match.
    template <class Predicate> unsigned evaluate(int node, Predicate &&predicate) const {
        auto &n = nodes[node];
        if (n.op == Node::Term)
            return predicate(n.left);
        auto a = evaluate(n.left, predicate);
        if (n.op == Node::Not)
            return ((a & 1) << 1) | ((a & 2) >> 1);
        if ((n.op == Node::And && a == 1) || (n.op == Node::Or && a == 2))
            return a;
        auto b = evaluate(n.right, predicate);
        if (n.op == Node::And)
            return ((a & 1) || (b & 1) ? 1 : 0) | ((a & 2) && (b & 2) ? 2 : 0);
        return ((a & 1) && (b & 1) ? 1 : 0) | ((a & 2) || (b & 2) ? 2 : 0);
    }
};
bool contentMatches(const std::string &path, const SearchProgram::Leaf &leaf,
                    const std::shared_ptr<std::atomic_bool> &cancel) {
    if (!leaf.options.searchContent)
        return false;
    auto stopped = [&] { return cancel && cancel->load(std::memory_order_relaxed); };
    // Reject symlinks, devices, FIFOs and sockets, including races after stat.
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    struct stat st{};
    if (::fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        ::close(fd);
        return false;
    }
    QFile file;
    if (!file.open(fd, QIODevice::ReadOnly, QFileDevice::AutoCloseHandle)) {
        ::close(fd);
        return false;
    }
    auto contains = [&](const QByteArray &bytes) {
        auto value = normalizedText(std::string_view(bytes.constData(), bytes.size()), leaf.options);
        return textMatch(value, leaf.value, leaf.options);
    };
    if (folded(path).ends_with(".pdf")) {
        static const QString pdf = QStandardPaths::findExecutable(QStringLiteral("pdftotext"));
        if (pdf.isEmpty())
            return false;
        // /proc/self/fd refers to the descriptor we validated, inherited by a
        // child modifier. No filename is interpreted by a shell.
        QProcess process;
        process.setChildProcessModifier([fd] { ::fcntl(fd, F_SETFD, 0); });
        process.start(pdf, {QStringLiteral("-enc"), QStringLiteral("UTF-8"),
                            QStringLiteral("/proc/self/fd/%1").arg(fd), QStringLiteral("-")});
        QByteArray tail;
        while (process.state() != QProcess::NotRunning) {
            if (stopped()) {
                process.kill();
                process.waitForFinished();
                return false;
            }
            process.waitForReadyRead(25);
            auto bytes = tail + process.readAllStandardOutput();
            if (contains(bytes)) {
                process.kill();
                process.waitForFinished();
                return true;
            }
            tail = bytes.right(std::max<std::size_t>(leaf.value.size() * 4 + 16, 4096));
            process.readAllStandardError();
        }
        return contains(tail + process.readAllStandardOutput());
    }
    QByteArray tail;
    while (!file.atEnd()) {
        if (stopped())
            return false;
        auto bytes = file.read(65536);
        if (bytes.isEmpty())
            break;
        // Plain text, not binary payloads. UTF-8 and local ASCII text accepted.
        if (bytes.contains('\0'))
            return false;
        auto window = tail + bytes;
        if (contains(window))
            return true;
        tail = window.right(std::max<std::size_t>(leaf.value.size() * 4 + 16, 4096));
    }
    return false;
}
} // namespace
