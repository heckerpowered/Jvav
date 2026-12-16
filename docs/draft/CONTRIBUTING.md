# Editing the Jvav language specification

Write for someone who needs to settle a question about a program. A reader should be able to cite the paragraph that answers it and tell whether the answer describes the current profile or a proposed design.

The [reading guide](chapters/profile.tex) explains how to interpret the draft. Keep conventions that affect the meaning of a clause there. This guide covers editorial choices.

## Preserve the status of each claim

| Part | What belongs there |
| --- | --- |
| [Current profile](chapters/profile.tex) | Behavior of the current compiler and library. Name Mamba when a claim depends on its implementation. |
| [Language design](chapters/design.tex) | Semantic requirements and explicitly identified proposals. Mark working notation as such. |
| [Grammar](chapters/grammar.tex) | Productions for the current profile and references to the rules that constrain them. |
| [Decision record](chapters/record.tex) | Open questions, alternatives, sources and revision history. |

An editorial change preserves the set of programs and behaviors a rule permits. If two plausible readings give different answers, describe the distinction and cite the relevant issue. Leaving a question open does not, by itself, grant an implementation permission to choose a behavior or declare the behavior undefined.

## Write a clause

1. **Name the subject.** Prefer a heading readers can look up, such as *Integer literals* or *Local mutation*. A short lead can explain why the subject matters.
2. **Define the terms first.** Use the same term for the same concept throughout. A binding can remain fixed while the object it denotes changes. Keep that distinction explicit.
3. **Give each numbered paragraph one principal rule.** Keep its conditions and exceptions close to it. Start a new paragraph when a reader might need to cite a separate requirement.
4. **Describe observable behavior.** State what a program can observe. Put possible implementation techniques in a note unless the technique itself is required.
5. **Illustrate the rule.** State any assumptions the example relies on. A reader who skips the lead, notes and examples should still have the complete rule.

## Choose precise verbs

Use direct English and the present tense. Expressions are evaluated, statements are executed, and declarations introduce names. Prefer a short sentence with an explicit subject when the actor matters.

| Meaning | Form | Example |
| --- | --- | --- |
| Definition or fact | Simple present | A source file is a compilation unit. |
| Requirement or prohibition | *must*, *must not* | The first token of a return operand must appear on the same line as `return`. |
| Permission | *may* | An implementation may parse files concurrently. |
| Capability or possibility | *can* | A call can have effects even when the called function is pure. |
| Advice | *should* | An example should state its assumptions. |

Reserve advice for explanatory material. Avoid *shall* and indirect introductions such as “is said to be”.

## Make the rule easy to cite

For example, the statement “The lexer reads the entire identifier before comparing it with a keyword” describes a scanning strategy. The following wording gives the recognition rule and its consequence separately.

> An identifier is recognized as a keyword only if its entire spelling matches that keyword.
>
> **Example** `returning` is a single identifier. The prefix `return` does not form a separate token.

Keep the identifier of a `draftclause` stable when revising its title. Use `\pnum` for body paragraphs, `\note{...}` for explanations, and `\clause{...}` or `\issue{...}` for references. When paragraphs move, check that citations such as `[basic.scope]/2` still identify the intended text.
