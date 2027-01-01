/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ===========
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
//======================

// Reduces a preprocessed shader to the code that can change its bytecode. Every shader includes the same large headers,
// so a key made of the raw text recompiles all of them for a comment, or for a function that only one of them calls.
// Anything this does not recognize is kept, a mistake can only cost a recompile and never reuse the wrong bytecode.
namespace spartan::shader_fingerprint
{
    struct Token
    {
        std::string_view text;
        bool is_identifier = false;
        bool is_string     = false;
        bool is_directive  = false;
        bool is_glued      = false; // no space before it, tells a++ + b from a + ++b
    };

    struct Declaration
    {
        size_t begin = 0;
        size_t end   = 0;
        std::string_view name; // empty when it has to stay
        bool is_reachable = false;
    };

    inline std::vector<Token> tokenize(const std::string_view source)
    {
        const auto is_word = [](const char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
        const auto is_digit = [](const char c) { return c >= '0' && c <= '9'; };

        std::vector<Token> tokens;
        tokens.reserve(source.size() / 4);
        const size_t size  = source.size();
        bool line_is_empty = true;
        bool is_glued      = false;
        for (size_t i = 0; i < size;)
        {
            const char c     = source[i];
            const char next  = i + 1 < size ? source[i + 1] : '\0';
            const size_t start = i;

            if (std::isspace(static_cast<unsigned char>(c)))
            {
                line_is_empty |= c == '\n';
                is_glued       = false;
                i++;
                continue;
            }

            if (c == '/' && (next == '/' || next == '*'))
            {
                const size_t close = source.find(next == '/' ? "\n" : "*/", i + 2);
                i                  = close == std::string_view::npos ? size : close + (next == '/' ? 0 : 2);
                is_glued           = false;
                continue;
            }

            Token token;
            token.is_glued = is_glued;
            if (c == '#' && line_is_empty)
            {
                const size_t close = source.find('\n', i);
                i                  = close == std::string_view::npos ? size : close;
                token.text         = source.substr(start, i - start);
                token.is_directive = true;

                // line markers move with every edit and change nothing
                const size_t word = token.text.find_first_not_of(" \t", 1);
                if (word == std::string_view::npos || is_digit(token.text[word]) || token.text.substr(word, 4) == "line")
                    continue;
            }
            else if (c == '"')
            {
                for (i++; i < size && source[i] != '"'; i++)
                {
                    i += source[i] == '\\' ? 1 : 0;
                }
                i               = i < size ? i + 1 : size;
                token.text      = source.substr(start, i - start);
                token.is_string = true;
            }
            else if (is_digit(c) || (c == '.' && is_digit(next)))
            {
                const bool is_hex = c == '0' && (next == 'x' || next == 'X');
                for (i++; i < size; i++)
                {
                    const bool is_exponent = !is_hex && (source[i] == '+' || source[i] == '-') && (source[i - 1] == 'e' || source[i - 1] == 'E');
                    if (!is_word(source[i]) && source[i] != '.' && !is_exponent)
                        break;
                }
                token.text = source.substr(start, i - start);
            }
            else if (is_word(c))
            {
                while (i < size && is_word(source[i]))
                {
                    i++;
                }
                token.text          = source.substr(start, i - start);
                token.is_identifier = true;
            }
            else
            {
                token.text = source.substr(start, 1);
                i++;
            }

            tokens.push_back(token);
            line_is_empty = false;
            is_glued      = true;
        }
        return tokens;
    }

    // Splits the file scope. Functions, structs, namespaces, single static values and resources get a name and can be dropped,
    // the rest stays. Resources have to stay where the bytecode lists the unused ones too.
    inline std::vector<Declaration> split_declarations(const std::vector<Token>& tokens, const bool keep_resources)
    {
        std::vector<Declaration> declarations;
        size_t i = 0;
        while (i < tokens.size())
        {
            if (tokens[i].text == ";")
            {
                i++;
                continue;
            }

            Declaration declaration;
            declaration.begin = i;
            if (tokens[i].is_directive)
            {
                declaration.end = ++i;
                declarations.push_back(declaration);
                continue;
            }

            std::string_view keyword;       // the first word, past any attributes
            std::string_view function_name;
            std::string_view scope_name;    // a struct or a namespace
            std::string_view value_name;
            bool has_assignment = false;
            bool has_list       = false;    // more than one variable
            bool has_register   = false;
            bool must_stay      = false;
            bool closed         = false;
            int32_t round = 0, square = 0, curly = 0;
            for (; i < tokens.size() && !closed; i++)
            {
                const Token& token           = tokens[i];
                const std::string_view text  = token.text;
                const bool is_top            = round == 0 && square == 0 && curly == 0;
                const Token* previous        = i > declaration.begin ? &tokens[i - 1] : nullptr;
                const bool follows_word      = previous && previous->is_identifier;
                if (token.is_identifier)
                {
                    if (is_top && keyword.empty())
                    {
                        keyword = text;
                    }
                    else if (is_top && scope_name.empty() && previous->text == keyword && (keyword == "struct" || keyword == "class" || keyword == "namespace"))
                    {
                        scope_name = text;
                    }
                    must_stay    |= is_top && text == "operator";
                    has_register |= is_top && text == "register";
                    continue;
                }
                if (token.is_string || token.is_directive || text.size() != 1)
                    continue;

                switch (text[0])
                {
                    case '(':
                        if (is_top && follows_word && !has_assignment && function_name.empty() && previous->text != "register" && previous->text != "packoffset")
                        {
                            function_name = previous->text;
                            must_stay    |= i >= declaration.begin + 2 && tokens[i - 2].text == ":"; // a member defined outside its struct
                        }
                        round++;
                        break;
                    case ')':
                        round--;
                        break;
                    case '[':
                        if (is_top && follows_word && value_name.empty())
                        {
                            value_name = previous->text;
                        }
                        square++;
                        break;
                    case ']':
                        square--;
                        break;
                    case '{':
                        curly++;
                        break;
                    case '}':
                    {
                        curly--;
                        const bool is_block    = keyword == "cbuffer" || keyword == "tbuffer" || keyword == "namespace";
                        const bool is_function = (!function_name.empty() || must_stay) && !has_assignment && scope_name.empty();
                        closed                 = round == 0 && square == 0 && curly == 0 && (is_block || is_function);
                        break;
                    }
                    case '=':
                        if (is_top)
                        {
                            if (follows_word && value_name.empty())
                            {
                                value_name = previous->text;
                            }
                            has_assignment = true;
                        }
                        break;
                    case ':':
                        if (is_top && follows_word && value_name.empty())
                        {
                            value_name = previous->text;
                        }
                        break;
                    case ',':
                        has_list |= is_top && !value_name.empty();
                        break;
                    case ';':
                        closed = is_top;
                        break;
                    default:
                        break;
                }
            }
            declaration.end = i;

            const bool is_block = keyword == "cbuffer" || keyword == "tbuffer" || keyword == "typedef" || keyword == "enum" || keyword == "using";
            if (!must_stay && !is_block && closed)
            {
                if (!scope_name.empty())
                {
                    const bool has_variable = keyword != "namespace" && tokens[declaration.end - 2].text != "}";
                    declaration.name        = has_variable ? std::string_view() : scope_name;
                }
                else if (!function_name.empty())
                {
                    declaration.name = function_name;
                }
                else if (!has_list && (keyword == "static" || (has_register && !keep_resources)))
                {
                    declaration.name = value_name;
                }
            }
            declarations.push_back(declaration);
        }
        return declarations;
    }

    // The code that the entry point can reach. An empty entry point keeps every declaration, a library exports all of its functions.
    inline std::string reachable_source(const std::string_view source, const std::string_view entry_point, const bool keep_resources)
    {
        const std::vector<Token> tokens        = tokenize(source);
        std::vector<Declaration> declarations  = split_declarations(tokens, keep_resources);

        std::unordered_map<std::string_view, std::vector<size_t>> named;
        std::vector<size_t> pending;
        const auto reach = [&](const size_t index)
        {
            if (!declarations[index].is_reachable)
            {
                declarations[index].is_reachable = true;
                pending.push_back(index);
            }
        };
        const auto reach_name = [&](const std::string_view name)
        {
            if (const auto it = named.find(name); it != named.end())
            {
                for (const size_t index : it->second)
                {
                    reach(index);
                }
            }
        };

        for (size_t i = 0; i < declarations.size(); i++)
        {
            if (!declarations[i].name.empty())
            {
                named[declarations[i].name].push_back(i);
            }
        }
        for (size_t i = 0; i < declarations.size(); i++)
        {
            if (entry_point.empty() || declarations[i].name.empty() || declarations[i].name == entry_point)
            {
                reach(i);
            }
        }
        while (!pending.empty())
        {
            const Declaration declaration = declarations[pending.back()];
            pending.pop_back();
            for (size_t i = declaration.begin; i < declaration.end; i++)
            {
                if (tokens[i].is_identifier)
                {
                    reach_name(tokens[i].text);
                }
                else if (tokens[i].is_string && tokens[i].text.size() > 2)
                {
                    reach_name(tokens[i].text.substr(1, tokens[i].text.size() - 2)); // [patchconstantfunc("name")]
                }
            }
        }

        std::string result;
        result.reserve(source.size() / 2);
        for (const Declaration& declaration : declarations)
        {
            if (!declaration.is_reachable)
                continue;

            for (size_t i = declaration.begin; i < declaration.end; i++)
            {
                const bool is_operator = i > declaration.begin && tokens[i].is_glued && !tokens[i].is_identifier && !tokens[i - 1].is_identifier;
                if (!is_operator)
                {
                    result += ' ';
                }
                result += tokens[i].text;
            }
            result += '\n';
        }
        return result;
    }
}
