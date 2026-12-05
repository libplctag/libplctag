# AI-generated Content Policy for Libplctag

- [AI-generated Content Policy for Libplctag](#ai-generated-content-policy-for-libplctag)
  - [Introduction](#introduction)
  - [Where AI Assistance is Used](#where-ai-assistance-is-used)
  - [Use of Contributed AI-Generated Content](#use-of-contributed-ai-generated-content)
    - [High Level Goals Given to AI](#high-level-goals-given-to-ai)
  - [Git Commits Attributed to AI](#git-commits-attributed-to-ai)
  - [Final Word](#final-word)

## Introduction

With the advent of better AI tools like Claude Fable, we are starting to include AI-generated content in our codebase.  This is a policy document to clarify what we will and will not accept.

## Where AI Assistance is Used

- modification of existing core library code.  E.g. refactoring, adding new features, fixing bugs, etc.  It also include passes to find possible security problems or other issues. Generally we are not AI coding completely new code.
- modfication/creation of test code.  E.g. adding new test cases, refactoring existing test code, etc.
- modification/creation of documentation.  E.g. adding new documentation, refactoring existing documentation, etc.
- modification/creation of build scripts.  E.g. CMake, GitHub CI, etc.
- prototyping possible solutions and new features.  This has been very productive.
- requirement discussions and analysis.  This is a conversation and you still need to guide it.

## Use of Contributed AI-Generated Content

We will, possibly, accept AI-generated code on the same basis that we accept human-generated code.  That is, if it is correct, useful, and does not introduce security or other problems, we will accept it.  However, we will not accept AI-generated code that is incorrect, insecure, or otherwise problematic.  With all code, include tests and documentation. There must be a clear problem statement and a clear solution. Be able to explain the code if we have questions.  **PLEASE** try to keep bug reports etc. concise.  I do not have time to read a book for each bug or security report.

If you are just flinging high level asks at the AI and taking whatever it generates, then no.  We do not want it.  

### High Level Goals Given to AI

- all of the Zen of Python, but for C.
- YAGNI
- The simplest thing that could possibly work.  Only change code if performance testing shows it needs to be changed.  Testing includes CPU, throughput, memory etc.
- assume that all input is malicious and that the code will be run in a hostile environment.
- support thousands of tags and hundreds of connections.  Do not overengineer this.
- write the code for humans to read.
- do not assume that memory allocation is free. 
  

## Git Commits Attributed to AI

Take any commits that say they came from Claude with suspicion.  Claude has a tendency to check things into Git even when we tell it not to in CLAUDE.md and AGENTS.md.  It also sometimes catches other files in the commit that it did not change or for which it decided to 'fix'.

## Final Word

AI is much closer than it was when this document was first written, but it still fails on several points:

- it does not actually understand anything.  So it can make mistakes that a human would not make.
- it makes unwritten assumptions.  Always make it give you all the assumptions and ask if they are correct.
- it still has a tendency to fix things that were not broken or to "improve" things that were already good.
- it still overengineers solutions to simple problems and fails to understand solutions that are required to be complicated.  E.g. networking code that AI generates is always aimed at maximizing throughput and number of supported connections. That just isn't an issue for industrial networking code.
- when it writes tests it is testing the existing code it wrote with that understanding.  So you need to be very careful about the test requirements and environment.
- It is far too verbose.

You still need to be able to read and understand the code and tests that it writes. If you do not understand it then you will not be able to catch the AI when it makes mistakes.
