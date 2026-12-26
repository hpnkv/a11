# Editor support for A11 Flow

Use the [VS Code extension](../vscode-plugin/) for native language services
or install the [Sublime Text grammar](sublime-text/) for syntax highlighting.

## VS Code

The extension starts `a11-flow serve --protocol lsp` for diagnostics, quick
fixes, semantic highlighting, formatting, completion, hover, symbols and
go-to-definition. The native workspace scanner finds action declarations in
Python, C++ and TypeScript. The [tooling guide](../doc/docs/guides/flow-tooling.md)
describes the service and its response formats.

The [TextMate grammars](vscode/) colour `.flow` files and Flow inside
strings in Python, TypeScript, JavaScript, Java, Kotlin, Go and C++.
The extension sends embedded source to the native service and translates
the returned offsets into positions in the host document.

## Generate syntax files

[The native generator](../cpp/a11/flow/generate.cc) produces both VS Code
grammars, the Sublime Text syntax and the [Pygments lexer](pygments/) used
by the [documentation site](../doc/hooks/flow_highlighting.py).

```sh
a11 flow syntax                        # check all generated files
a11 flow syntax --generate             # regenerate all files
a11 flow syntax --target vscode --generate
a11 flow syntax --target vscode-injection --generate
```

Run [the editor tests](../a11/flow/tests/test_editor_support.py) to check
the generated files and the VS Code grammar registrations.
