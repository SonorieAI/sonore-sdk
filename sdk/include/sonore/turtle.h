// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: enough Turtle to read an LV2 bundle.
//
// LV2 describes its plugins in RDF, serialised as Turtle. A host cannot even
// learn a plugin's NAME without parsing it, which is why hosting LV2 needs
// this and hosting CLAP or VST3 does not.
//
// This is a SUBSET, and the boundary is stated rather than discovered:
//
//   Supported: @prefix and @base, absolute and prefixed names, `a` as
//   rdf:type, predicate lists with `;`, object lists with `,`, blank nodes
//   both anonymous and labelled, single- and triple-quoted strings with
//   escapes, language tags, datatype suffixes, numbers, booleans, comments,
//   and collections.
//
//   Not supported: nothing else. In particular there is no attempt at
//   named graphs or TriG, and a document using them is REFUSED rather than
//   half-read. A parser that quietly skips what it does not understand hands
//   its caller a plugin description with a hole in it, and the caller has no
//   way to tell.
//
// The output is triples with blank nodes given generated labels, which is all
// a bundle reader needs: it looks up subjects by type and follows predicates.

#pragma once

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace sonore {
namespace turtle {

/** One RDF statement as the parser emits it: subject, predicate, object.
 *  Names are stored resolved -- prefixed names expanded against the
 *  document's prefixes and relative references against the base -- and
 *  blank nodes as `_:` labels, generated for the anonymous ones, so two
 *  triples about the same thing compare equal as strings. A literal object
 *  is its text, without quotes or language tag. */
struct Triple {
  std::string subject;
  std::string predicate;
  std::string object;
  /** True when the object was a literal rather than a URI or blank node. The
   *  difference matters: <http://example/5> and "5" are not the same thing,
   *  and a reader that treated them alike would follow a string as a link. */
  bool objectIsLiteral = false;
  /** The literal's datatype URI, or empty. Kept because lv2:minimum 0 and
   *  lv2:minimum "0" mean different things to a strict reader. */
  std::string datatype;
};

/** One document's triples, with the prefixes it declared. */
struct Document {
  std::vector<Triple> triples;
  std::map<std::string, std::string> prefixes;

  /** Every object of (subject, predicate). Returns an empty vector rather
   *  than failing: a predicate a bundle never stated is a normal thing, not
   *  an error. */
  std::vector<std::string> objects(const std::string& subject,
                                   const std::string& predicate) const {
    std::vector<std::string> found;
    for (const Triple& t : triples)
      if (t.subject == subject && t.predicate == predicate) found.push_back(t.object);
    return found;
  }

  /** The first object of (subject, predicate), or an empty string. */
  std::string object(const std::string& subject, const std::string& predicate) const {
    for (const Triple& t : triples)
      if (t.subject == subject && t.predicate == predicate) return t.object;
    return std::string();
  }

  /** Every subject of a given rdf:type. */
  std::vector<std::string> subjectsOfType(const std::string& type) const {
    std::vector<std::string> found;
    for (const Triple& t : triples)
      if (t.predicate == "http://www.w3.org/1999/02/22-rdf-syntax-ns#type" && t.object == type)
        found.push_back(t.subject);
    return found;
  }

  bool hasType(const std::string& subject, const std::string& type) const {
    for (const Triple& t : triples)
      if (t.subject == subject && t.object == type &&
          t.predicate == "http://www.w3.org/1999/02/22-rdf-syntax-ns#type")
        return true;
    return false;
  }
};

namespace detail {

inline bool isNameStart(char c) {
  return std::isalpha((unsigned char) c) || c == '_' || (unsigned char) c >= 0x80;
}
inline bool isNameChar(char c) {
  return isNameStart(c) || std::isdigit((unsigned char) c) || c == '-' || c == '.' || c == '%';
}

/** One pass over one document. A struct rather than a pile of free functions
 *  because every step needs the cursor, the prefixes and the blank-node
 *  counter, and threading three references through everything reads worse
 *  than holding them. */
struct Parser {
  const std::string& text;
  size_t pos = 0;
  std::string base;
  bool baseIsUri = false; ///< The document's own, and no longer the directory it is in.
  Document* out = nullptr;
  int blankCounter = 0;

  /** How deep collections and blank nodes may nest. Each level is a C++
   *  frame, and this runs inside a host scanning bundles it did not write: a
   *  few kilobytes of "((((" used to overflow the scanning process's stack.
   *  A real TTL nests three or four deep. */
  static constexpr int kMaxNesting = 64;
  int nesting = 0;
  struct NestGuard {
    int& depth;
    explicit NestGuard(int& d) : depth(++d) {}
    ~NestGuard() { --depth; }
    NestGuard(const NestGuard&) = delete;
    NestGuard& operator=(const NestGuard&) = delete;
  };

  Parser(const std::string& t, const std::string& baseUri, Document* d)
      : text(t), base(baseUri), out(d) {}

  bool atEnd() const { return pos >= text.size(); }
  char peek() const { return pos < text.size() ? text[pos] : '\0'; }

  void skipSpace() {
    for (;;) {
      while (pos < text.size() && std::isspace((unsigned char) text[pos])) ++pos;
      if (pos < text.size() && text[pos] == '#') {
        while (pos < text.size() && text[pos] != '\n' && text[pos] != '\r') ++pos;
        continue;
      }
      return;
    }
  }

  bool literalAhead(const char* word) {
    const size_t n = std::strlen(word);
    if (text.compare(pos, n, word) != 0) return false;
    // A keyword has to end: "@prefixed" is not "@prefix".
    size_t after = pos + n;
    // So does "true." at the end of a statement, but "true.x:y" is a name.
    if (after < text.size() && text[after] == '.') ++after;
    if (after < text.size() && isNameChar(text[after])) return false;
    // "a:b" is a name in the prefix a, and not the verb a.
    if (after < text.size() && text[after] == ':' && word[0] != '@') return false;
    return true;
  }

  /** PREFIX or BASE the way SPARQL writes them, which Turtle 1.1 allows in
   *  any case and with no full stop after. A space has to follow: a prefix
   *  may itself be called prefix. */
  bool sparqlAhead(const char* word) const {
    size_t i = 0;
    for (; word[i]; ++i)
      if (pos + i >= text.size() || (text[pos + i] & ~0x20) != word[i]) return false;
    return pos + i < text.size() && std::isspace((unsigned char) text[pos + i]);
  }

  std::string freshBlank() { return "_:sonore" + std::to_string(++blankCounter); }

  /** A \uXXXX or \UXXXXXXXX escape, with `pos` on the u or U: the code point
   *  appended as UTF-8, and `pos` left on the escape's last digit. False for
   *  an escape that is short or not hexadecimal, which the grammar does not
   *  allow. A code point no UTF-8 can carry -- a surrogate, or past U+10FFFF
   *  -- is U+FFFD.
   *
   *  The code point used to be cast to one char, so "Café" read as the
   *  Latin-1 byte E9 -- a plugin name that is not UTF-8 -- and \U was not
   *  known at all and read as a U and its digits. */
  bool readUnicodeEscape(std::string* into) {
    const size_t digits = text[pos] == 'U' ? 8 : 4;
    if (pos + digits >= text.size()) return false;
    uint32_t cp = 0;
    for (size_t i = 1; i <= digits; ++i) {
      const char c = text[pos + i];
      const int v = c >= '0' && c <= '9'   ? c - '0'
                    : c >= 'a' && c <= 'f' ? c - 'a' + 10
                    : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                           : -1;
      if (v < 0) return false;
      cp = (cp << 4) | (uint32_t) v;
    }
    pos += digits;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) {
      *into += (char) cp;
    } else if (cp < 0x800) {
      *into += (char) (0xC0 | (cp >> 6));
      *into += (char) (0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      *into += (char) (0xE0 | (cp >> 12));
      *into += (char) (0x80 | ((cp >> 6) & 0x3F));
      *into += (char) (0x80 | (cp & 0x3F));
    } else {
      *into += (char) (0xF0 | (cp >> 18));
      *into += (char) (0x80 | ((cp >> 12) & 0x3F));
      *into += (char) (0x80 | ((cp >> 6) & 0x3F));
      *into += (char) (0x80 | (cp & 0x3F));
    }
    return true;
  }

  /** Resolve a relative reference against the base: the directory the document
   *  is in, for <plugin.ttl> beside the manifest, until the document names a
   *  base of its own. That one is a URI, and only its last segment gives way. */
  std::string resolve(std::string ref) const {
    // A scheme: http:, urn:, mailto:. A colon further in is a part of the name.
    const size_t end = ref.find_first_of(":/?#");
    if (end != std::string::npos && end > 0 && ref[end] == ':') return ref;
    if (base.empty()) return ref;
    if (baseIsUri) {
      const std::string whole = base.substr(0, base.find('#'));
      if (ref.empty() || ref[0] == '#') return whole + ref;
      const std::string path = whole.substr(0, whole.find('?'));
      if (ref[0] == '?') return path + ref;
      const size_t scheme = path.find("://");
      if (ref.compare(0, 2, "//") == 0) return path.substr(0, scheme == std::string::npos ? 0 : scheme + 1) + ref;
      const size_t root = scheme == std::string::npos ? 0 : path.find('/', scheme + 3); // where the host's name ends
      if (ref[0] == '/') return path.substr(0, root) + ref;
      if (root == std::string::npos) return path + "/" + ref;
      std::string folder = path.substr(0, path.rfind('/') + 1);
      if (ref == "." || ref == "..") ref += '/';
      for (;;) {
        if (ref.compare(0, 2, "./") == 0) {
          ref.erase(0, 2);
        } else if (ref.compare(0, 3, "../") == 0) {
          ref.erase(0, 3);
          if (folder.size() > root + 1) folder.erase(folder.rfind('/', folder.size() - 2) + 1);
        } else {
          return folder + ref;
        }
      }
    }
    if (ref.empty()) return base;
    std::string prefix = base;
    if (!prefix.empty() && prefix.back() != '/' && prefix.back() != '\\') prefix += '/';
    return prefix + ref;
  }

  bool parseUriRef(std::string* value) {
    if (peek() != '<') return false;
    ++pos;
    std::string raw;
    while (pos < text.size() && text[pos] != '>') {
      if (text[pos] == '\\' && pos + 1 < text.size()) {
        // \uXXXX or \UXXXXXXXX inside a URI. Rare, and skipping it silently
        // would build a URI that does not match the one the plugin publishes.
        ++pos;
        if (text[pos] == 'u' || text[pos] == 'U') {
          if (!readUnicodeEscape(&raw)) return false;
          ++pos;
          continue;
        }
      }
      raw += text[pos++];
    }
    if (pos >= text.size()) return false;
    ++pos; // '>'
    *value = resolve(raw);
    return true;
  }

  bool parsePrefixedName(std::string* value) {
    const size_t start = pos;
    std::string prefix;
    while (pos < text.size() && text[pos] != ':' && isNameChar(text[pos])) ++pos;
    if (pos >= text.size() || text[pos] != ':') {
      pos = start;
      return false;
    }
    prefix = text.substr(start, pos - start);
    ++pos; // ':'
    std::string local;
    // Only the first colon divides a name: ui::idle is ":idle" in ui. And a
    // backslash lets in what would otherwise end it. All 72 of the Guitarix
    // bundles write the first, and none of them could be hosted.
    size_t afterEscape = 0;
    while (pos < text.size()) {
      if (text[pos] == '\\' && pos + 1 < text.size() && text[pos + 1] != '\0' &&
          std::strchr("_~.-!$&'()*+,;=/?#@%", text[pos + 1])) {
        local += text[pos + 1];
        pos += 2;
        afterEscape = local.size();
      } else if (isNameChar(text[pos]) || text[pos] == ':') {
        local += text[pos++];
      } else {
        break;
      }
    }
    // A trailing dot belongs to the statement, not the name.
    while (local.size() > afterEscape && local.back() == '.') {
      local.pop_back();
      --pos;
    }
    auto found = out->prefixes.find(prefix);
    if (found == out->prefixes.end()) return false; // undeclared: a real error
    *value = found->second + local;
    return true;
  }

  bool parseString(std::string* value) {
    const char quote = peek();
    if (quote != '"' && quote != '\'') return false;
    const bool triple = text.compare(pos, 3, std::string(3, quote)) == 0;
    pos += triple ? 3 : 1;
    std::string result;
    for (;;) {
      if (pos >= text.size()) return false;
      if (triple && text.compare(pos, 3, std::string(3, quote)) == 0) {
        pos += 3;
        break;
      }
      if (!triple && text[pos] == quote) {
        ++pos;
        break;
      }
      if (text[pos] == '\\' && pos + 1 < text.size()) {
        ++pos;
        switch (text[pos]) {
          case 'n': result += '\n'; break;
          case 'r': result += '\r'; break;
          case 't': result += '\t'; break;
          case 'b': result += '\b'; break;
          case 'f': result += '\f'; break;
          case '\\': result += '\\'; break;
          case '"': result += '"'; break;
          case '\'': result += '\''; break;
          case 'u':
          case 'U':
            if (!readUnicodeEscape(&result)) return false;
            break;
          default: result += text[pos]; break;
        }
        ++pos;
        continue;
      }
      result += text[pos++];
    }
    *value = result;
    return true;
  }

  /** A number or a boolean, which Turtle writes bare. */
  bool parseBareLiteral(std::string* value, std::string* datatype) {
    const size_t start = pos;
    if (literalAhead("true") || literalAhead("false")) {
      const size_t n = literalAhead("true") ? 4u : 5u;
      *value = text.substr(pos, n);
      *datatype = "http://www.w3.org/2001/XMLSchema#boolean";
      pos += n;
      return true;
    }
    if (peek() != '+' && peek() != '-' && peek() != '.' && !std::isdigit((unsigned char) peek()))
      return false;
    if (peek() == '+' || peek() == '-') ++pos;
    bool digits = false, dot = false, exponent = false;
    while (pos < text.size()) {
      const char c = text[pos];
      if (std::isdigit((unsigned char) c)) {
        digits = true;
        ++pos;
      } else if (c == '.' && !dot && !exponent) {
        // A dot ENDS the statement unless a digit follows it, which is the
        // one genuinely ambiguous character in the grammar.
        if (pos + 1 >= text.size() || !std::isdigit((unsigned char) text[pos + 1])) break;
        dot = true;
        ++pos;
      } else if ((c == 'e' || c == 'E') && digits && !exponent) {
        exponent = true;
        ++pos;
        if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) ++pos;
      } else {
        break;
      }
    }
    if (!digits) {
      pos = start;
      return false;
    }
    *value = text.substr(start, pos - start);
    *datatype = exponent ? "http://www.w3.org/2001/XMLSchema#double"
                : dot    ? "http://www.w3.org/2001/XMLSchema#decimal"
                         : "http://www.w3.org/2001/XMLSchema#integer";
    return true;
  }

  /** The two terms that recurse: a blank node's predicate list and a
   *  collection's items. Only ever reached through parseObject, which holds
   *  the nesting guard around this call. */
  bool parseNested(std::string* value) {
    if (peek() == '[') {
      ++pos;
      *value = freshBlank();
      skipSpace();
      if (peek() == ']') {
        ++pos;
        return true;
      }
      if (!parsePredicateList(*value)) return false;
      skipSpace();
      if (peek() != ']') return false;
      ++pos;
      return true;
    }

    if (peek() == '(') {
      // An RDF collection: a chain of rdf:first / rdf:rest ending in rdf:nil.
      ++pos;
      const std::string rdf = "http://www.w3.org/1999/02/22-rdf-syntax-ns#";
      std::vector<std::string> items;
      std::vector<bool> literals;
      std::vector<std::string> types;
      for (;;) {
        skipSpace();
        if (peek() == ')') {
          ++pos;
          break;
        }
        if (atEnd()) return false;
        std::string item, type;
        bool lit = false;
        if (!parseObject(&item, &lit, &type)) return false;
        items.push_back(item);
        literals.push_back(lit);
        types.push_back(type);
      }
      if (items.empty()) {
        *value = rdf + "nil";
        return true;
      }
      std::string head = freshBlank();
      *value = head;
      for (size_t i = 0; i < items.size(); ++i) {
        out->triples.push_back({head, rdf + "first", items[i], literals[i], types[i]});
        const std::string tail = (i + 1 < items.size()) ? freshBlank() : rdf + "nil";
        out->triples.push_back({head, rdf + "rest", tail, false, ""});
        head = tail;
      }
      return true;
    }

    return false;
  }

  /** Any term in object position. Blank nodes and collections recurse, which
   *  is why this emits triples as it goes rather than returning a tree. */
  bool parseObject(std::string* value, bool* isLiteral, std::string* datatype) {
    skipSpace();
    *isLiteral = false;
    datatype->clear();

    if (peek() == '<') return parseUriRef(value);

    if (peek() == '[' || peek() == '(') {
      // One guard for both, released however parseNested returns.
      NestGuard guard(nesting);
      if (nesting > kMaxNesting) return false;
      return parseNested(value);
    }

    if (text.compare(pos, 2, "_:") == 0) {
      pos += 2;
      std::string label;
      while (pos < text.size() && isNameChar(text[pos])) label += text[pos++];
      while (!label.empty() && label.back() == '.') { // the statement's, as after a name
        label.pop_back();
        --pos;
      }
      *value = "_:" + label;
      return true;
    }

    if (peek() == '"' || peek() == '\'') {
      if (!parseString(value)) return false;
      *isLiteral = true;
      if (peek() == '@') {
        ++pos;
        while (pos < text.size() && (std::isalnum((unsigned char) text[pos]) || text[pos] == '-'))
          ++pos;
      } else if (text.compare(pos, 2, "^^") == 0) {
        pos += 2;
        std::string type;
        if (peek() == '<') {
          if (!parseUriRef(&type)) return false;
        } else if (!parsePrefixedName(&type)) {
          return false;
        }
        *datatype = type;
      }
      return true;
    }

    std::string bare, bareType;
    if (parseBareLiteral(&bare, &bareType)) {
      *value = bare;
      *isLiteral = true;
      *datatype = bareType;
      return true;
    }
    return parsePrefixedName(value);
  }

  bool parseVerb(std::string* value) {
    skipSpace();
    if (literalAhead("a")) {
      pos += 1;
      *value = "http://www.w3.org/1999/02/22-rdf-syntax-ns#type";
      return true;
    }
    if (peek() == '<') return parseUriRef(value);
    return parsePrefixedName(value);
  }

  bool parsePredicateList(const std::string& subject) {
    for (;;) {
      skipSpace();
      if (peek() == ']' || peek() == '.' || atEnd()) return true;

      std::string predicate;
      if (!parseVerb(&predicate)) return false;

      for (;;) {
        std::string object, datatype;
        bool isLiteral = false;
        if (!parseObject(&object, &isLiteral, &datatype)) return false;
        out->triples.push_back({subject, predicate, object, isLiteral, datatype});
        skipSpace();
        if (peek() == ',') {
          ++pos;
          continue;
        }
        break;
      }

      skipSpace();
      if (peek() == ';') {
        // "a ; b ; ." is legal, and so is "a ;; b": with nothing between them,
        // or after the last, they are one.
        while (peek() == ';') {
          ++pos;
          skipSpace();
        }
        continue;
      }
      return true;
    }
  }

  bool parseDirective() {
    const bool sparql = peek() != '@'; // Only Turtle's own ends with a full stop.
    if (sparql ? sparqlAhead("PREFIX") : literalAhead("@prefix")) {
      pos += sparql ? 6 : 7;
      skipSpace();
      std::string prefix;
      while (pos < text.size() && text[pos] != ':') prefix += text[pos++];
      if (pos >= text.size()) return false;
      ++pos; // ':'
      skipSpace();
      std::string uri;
      if (!parseUriRef(&uri)) return false;
      out->prefixes[prefix] = uri;
      if (sparql) return true;
      skipSpace();
      if (peek() != '.') return false;
      ++pos;
      return true;
    }
    if (sparql ? sparqlAhead("BASE") : literalAhead("@base")) {
      pos += sparql ? 4 : 5;
      skipSpace();
      std::string uri;
      if (!parseUriRef(&uri)) return false;
      // Not for <>, which is the base there was: taken for a URI, the bundle's
      // directory gave way as a last segment, and its files were beside it.
      if (uri != base) baseIsUri = true;
      base = uri;
      if (sparql) return true;
      skipSpace();
      if (peek() != '.') return false;
      ++pos;
      return true;
    }
    return false;
  }

  bool run() {
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) pos = 3; // the mark some editors begin a file with
    for (;;) {
      skipSpace();
      if (atEnd()) return true;

      if (peek() == '@' || sparqlAhead("PREFIX") || sparqlAhead("BASE")) {
        if (!parseDirective()) return false;
        continue;
      }
      if (literalAhead("GRAPH")) return false; // TriG, which this is not

      std::string subject, datatype;
      bool isLiteral = false;
      if (!parseObject(&subject, &isLiteral, &datatype)) return false;
      if (isLiteral) return false; // a literal cannot be a subject

      if (!parsePredicateList(subject)) return false;
      skipSpace();
      if (peek() != '.') return false;
      ++pos;
    }
  }
};

} // namespace detail

/** Parse a Turtle document. `baseUri` resolves relative references -- for a
 *  bundle, the directory the file lives in, with or without its last slash --
 *  until the document names a base of its own. */
inline bool parse(const std::string& text, const std::string& baseUri, Document* out) {
  if (!out) return false;
  out->triples.clear();
  out->prefixes.clear();
  detail::Parser parser(text, baseUri, out);
  return parser.run();
}

} // namespace turtle
} // namespace sonore
