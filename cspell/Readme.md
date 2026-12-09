### run code spell check

```shell
sudo npm install -g cspell
cspell "**/*.md"
```

### Add new words to code spell check

Add valid technical terms to `cspell/project-words.txt` (one word per line), or
use the repository helper to add words and run the checks:

```shell
./scripts/pre-commit-check.sh fix --add-word binutils askpass
```

### Use code spell check in vscode

<https://marketplace.visualstudio.com/items?itemName=streetsidesoftware.code-spell-checker>
