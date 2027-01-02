# Editing the Jvav language specification

Write for someone who needs to settle a question about a program. A reader should be able to cite the paragraph that answers it and tell whether it states a language rule or describes a proposal.

The [reading guide](chapters/profile.tex) explains how to interpret the draft. Keep conventions that affect the meaning of a clause there. This guide covers editorial choices.

## Find the source for a clause

Start with the [English draft](J0001R1.pdf) or the [Simplified Chinese draft](J0001R1-zh-CN.pdf). Search the chapter sources for the clause identifier, such as `effect.pure`. Identifiers are shared across editions, so they are more useful than page numbers when discussing a change.

To build both PDFs from the repository root, use a full TeX Live installation with XeLaTeX and latexmk.

```sh
cd docs/draft
latexmk -xelatex J0001R1.tex
latexmk -xelatex J0001R1-zh-CN.tex
```

## Refresh the standard library

Both editions include the same [generated synopses](chapters/generated/). A PDF build uses these files directly. After changing a public declaration, an instruction list or compiler inference, run the following from the repository root with Python 3 and a Jvav language server built from the corresponding compiler revision. Substitute its path if needed.

```sh
python3 docs/draft/tools/generate_library.py --lsp build/managed/lsp
```

The [generator](tools/generate_library.py) checks its editorial groups against the bundled module list in `src/stdlib/detail/modules.tsv`. New modules automatically appear at the end of the informative supplement. Assign them to a group and describe their behavior in both editions when specifying their contracts. The separate compatibility and example sources are listed in `SUPPLEMENT`. Generated target SDK headers are indexed by the platform tools. The extractor joins continued parameter lists and contract lines, then emits one public declaration per entry. It retains overloads, extension receivers, target selectors, fields, register sets and explicit contracts. It omits private functions, file-local bindings and bodies, except for the target syscall constants.

The namespace index links each name to its first synopsis. Built-in signatures come from the editor's instruction reference. Managed mnemonic groups come from the JVM and MSIL tables. Native assembly catalog records alone do not declare callable functions. For ordinary scalar and integer formatting functions, the generator opens the actual library files through LSP and extracts the compiler-formatted signature from hover. Keep these observations informative. Review the generated changes alongside both language editions and regenerate the PDFs with the commands above.

## Preserve the status of each claim

| Part | What belongs there |
| --- | --- |
| [Language rules](chapters/profile.tex) | Source forms and observable behavior, including [storage and text](chapters/storage.tex). Section 11 in [design.tex](chapters/design.tex) defines purity and includes the exception rules from [exceptions.tex](chapters/exceptions.tex). |
| [Standard library](chapters/library.tex) | Sections 12–16 specify interfaces and behavior. Section 17 collects compiler observations, compatibility sources and experimental machine descriptions. |
| [Proposals](chapters/design.tex) | Sections 18–25 describe proposed semantics. Mark working notation as such. |
| [Syntax](chapters/grammar.tex) | Productions for the language and references to the rules that constrain them. |
| [Decision record](chapters/record.tex) | Open questions and revision history. |

An editorial change preserves the set of programs and behaviors a rule permits. If two plausible readings give different answers, describe the distinction and cite the relevant issue. Leaving a question open does not, by itself, grant an implementation permission to choose a behavior or declare the behavior undefined.

## Write a clause

1. **Name the subject.** Prefer a heading readers can look up, such as *Integer literals* or *Local mutation*. A short lead can explain why the subject matters.
2. **Define the terms first.** Use the same term for the same concept throughout. A binding can remain fixed while the object it denotes changes. Keep that distinction explicit.
3. **Give each numbered paragraph one principal rule.** Keep its conditions and exceptions close to it. Start a new paragraph when a reader might need to cite a separate requirement.
4. **Describe observable behavior.** State what a program can observe. Keep compiler internals, backend choices and build instructions in project documentation. Define purity in terms of permitted operations and their side effects.
5. **Illustrate the rule.** State any assumptions the example relies on. A reader who skips the lead, notes and examples should still have the complete rule.

Use the [Jvav naming convention](../../CONTRIBUTING.md#naming-jvav-code) for new examples. Write `memory_order.sequentially_consistent` in full. Preserve the spelling of names from other languages when quoting their interfaces.

## Choose precise verbs

Use direct English and the present tense. Expressions are evaluated, statements are executed, and declarations introduce names. Prefer a short sentence with an explicit subject when the actor matters.

| Meaning | Form | Example |
| --- | --- | --- |
| Definition or fact | Simple present | A source file is a compilation unit. |
| Requirement or prohibition | *must*, *must not* | The first token of a return operand must appear on the same line as `return`. |
| Permission | *may* | An implementation may parse files concurrently. |
| Capability or possibility | *can* | Argument evaluation can have side effects even when the called function is pure. |
| Advice | *should* | An example should state its assumptions. |

Reserve advice for explanatory material. Avoid *shall* and indirect introductions such as “is said to be”.

## Keep the editions in sync

Write Markdown documentation in English, including the [design notes](discussion.md). Keep both English and Simplified Chinese editions of the specification itself.

Update the [Simplified Chinese edition](chapters/zh-CN/) with the English text. Keep clause identifiers, numbered paragraphs, issue identifiers, code examples and productions aligned. Translate *side effect* as 副作用 and *syntax* as 语法.

## Make the rule easy to cite

For example, the statement “The lexer reads the entire identifier before comparing it with a keyword” describes a scanning strategy. The following wording gives the recognition rule and its consequence separately.

> An identifier is recognized as a keyword only if its entire spelling matches that keyword.
>
> **Example** `returning` is a single identifier. The prefix `return` does not form a separate token.

Keep the identifier of a `draftclause` stable when revising its title. Use `\pnum` for body paragraphs, `\note{...}` for explanations, and `\clause{...}` or `\issue{...}` for references. When paragraphs move, check that citations such as `[basic.scope]/2` still identify the intended text.
