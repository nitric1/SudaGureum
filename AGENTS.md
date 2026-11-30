# SudaGureum contributor guidelines

## Documentation language

Write all new and updated SudaGureum project documentation in English. This applies to this file, the README, product and implementation plans, and other documents under `Docs/`.

Omit Git commit IDs, both abbreviated and full, from documentation and commit messages. When citing earlier work, use the source branch, file, or function name.

## README scope

Keep the README concise and organized by topic. Focus on the project's purpose, setup and operation requirements, essential data-management notes, test commands, and links to plans. Do not document behavior that readers can discover by running or testing the program, such as individual message rendering rules. Do not append feature-by-feature implementation notes or detailed test-case inventories.

## C++ includes

Place angle-bracket includes (`#include <...>`) used by the SudaGureum application or its C++ tests in `SudaGureum/Common.h`. This includes standard library, platform, and third-party headers. Keep platform guards around platform-specific headers there. The sole exception is `SudaGureum/RapidJson.h`, the shared header for RapidJSON configuration and `<rapidjson/...>` includes. In individual headers and source files, use quoted includes for project headers.

## Commit scope and verification

- Start each commit subject with a capitalized English verb in the imperative mood. Omit Conventional Commit prefixes such as `feat:` and `fix:`.
- Each implementation commit should complete the smallest feature or fix that can be built and tested independently. Include the caller changes and tests needed for that behavior in the same commit.
- Split a plan item into separate commits when it contains behaviors that can be verified independently. Checking out any commit must give a working build with all features delivered up to that point accessible through their normal entry points. Each commit must stand on its own, including when later commits and unstaged files are absent.
- Before each implementation commit, build the project from the sources that will be committed. Run the relevant tests or exercise the changed behavior and any existing behavior it affects. If a check fails, fix the issue and repeat the check before committing.
- Explain why the change is needed in the commit message. Omit details a reader can infer from the diff, as well as descriptions of builds, tests, and verification results.
