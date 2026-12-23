# Contributing
Read our contribution guide in our organization level
[docs](https://docs.lizardbyte.dev/latest/developers/contributing.html).

## Recommended Tools

| Tool                                                                                                                                                                           | Description                                                             |
|--------------------------------------------------------------------------------------------------------------------------------------------------------------------------------|-------------------------------------------------------------------------|
| <a href="https://www.jetbrains.com/clion/"><img src="https://resources.jetbrains.com/storage/products/company/brand/logos/CLion_icon.svg" width="30" height="30"></a><br>CLion | Recommended IDE for C and C++ development. Free for non-commercial use. |

## Project Patterns

### SQLite profile migrations

The migrations table records each applied version. Version 1 stores application IDs and paired clients.
Version 2 enforces unique client IDs. Version 3 adds settings, account data and the application catalog.
These steps let preview profiles upgrade without resetting shortcuts or pairings.

When changing the schema in `src/state_store.cpp`, follow this pattern.

1. Increment `current_version`. Leave existing migration steps intact.
2. In `apply_migrations`, guard the new step with `version < N && target >= N`. Apply the schema
   and data changes, then record version `N` in `migrations`. Use the existing transaction so a
   failure rolls back both the changes and the version record.
3. Add the reverse step before earlier downgrades, guarded by `version >= N && target < N`.
   Preserve data that older versions can safely ignore. Remove the version record last.
4. Extend `tests/unit/test_state_store.cpp` with fresh creation, upgrade, downgrade, re-upgrade
   and failed migration cases. Check that shortcut IDs and pairings survive and a failed migration
   can be retried.

### Web UI
* The Web UI uses [Vite](https://vitejs.dev) as its build system.
* The Web UI is a [Vue Router](https://router.vuejs.org) single-page application. Vite builds one `index.html` entry
  document, and the route implementations remain split into Vue components in `./src_assets/common/assets/web`.
* Browser routes use history mode. Sunshine serves the same `index.html` entry document for every Web UI route,
  while API and static asset routes continue to be handled independently by the configuration server.
* The Style System is provided by [Bootstrap](https://getbootstrap.com).
* Icons are provided by [Lucide](https://lucide.dev) and [Simple Icons](https://simpleicons.org).
* The JS framework used by the more interactive pages is [Vue.js](https://vuejs.org).

#### Building

@tabs{
  @tab{CMake |:| ```bash
    cmake -B build -G Ninja -S .
    cmake --build build --target web-ui
    ```}
  @tab{Manual |:| ```bash
    npm run dev
    ```}
}

#### Testing

Run the Web UI unit tests with:

```bash
npm test
```

### Localization
Sunshine and related LizardByte projects are being localized into various languages.
The default language is `en` (English).

![](https://app.lizardbyte.dev/dashboard/crowdin/LizardByte_graph.svg)

@admonition{Community |:| We are looking for language coordinators to help approve translations.
The goal is to have the bars above filled with green!
If you are interested, please reach out to us on our Discord server.}

#### CrowdIn
The translations occur on [CrowdIn][crowdin-url].
Anyone is free to contribute to the localization there.

##### Translation Basics
* The brand names *LizardByte* and *Sunshine* should never be translated.
* Other brand names should never be translated. Examples include *AMD*, *Intel*, and *NVIDIA*.

##### CrowdIn Integration
How does it work?

When the English source strings in `./src_assets/common/assets/web/public/assets/locale/en.json` change on the
*master* branch, they are synced to CrowdIn automatically.

When translations are updated on CrowdIn, a push gets made to the *l10n_master* branch and a PR is made against the
*master* branch. Once the PR is merged, all updated translations are part of the project and will be included in the
next release.

#### Extraction

##### Web UI
Sunshine uses [Vue I18n](https://vue-i18n.intlify.dev) for localizing the UI.
The following is a simple example of how to use it.

* Add the string to the `./src_assets/common/assets/web/public/assets/locale/en.json` file, in English.
  ```json
  {
   "index": {
     "welcome": "Hello, Sunshine!"
   }
  }
  ```

  > [!NOTE]
  > The JSON keys should be sorted alphabetically. You can use [jsonabc](https://novicelab.org/jsonabc)
  > to sort the keys.

  > [!IMPORTANT]
  > Due to the integration with Crowdin, it is important to only add strings to the *en.json* file,
  > and to not modify any other language files. After the PR is merged, the translations can take place
  > on [CrowdIn][crowdin-url]. Once the translations are complete, a PR will be made
  > to merge the translations into Sunshine.

* Use the string in the Vue component.
  ```html
  <template>
    <div>
      <p>{{ $t('index.welcome') }}</p>
    </div>
  </template>
  ```

  > [!TIP]
  > More formatting examples can be found in the
  > [Vue I18n guide](https://kazupon.github.io/vue-i18n/guide/formatting.html).

### Testing

#### Clang Format
Source code is tested against the `.clang-format` file for linting errors.

From the repository root, apply clang-format locally with the installed lizardbyte-common script. This will modify
files in place.

```bash
uv sync --locked
uv run --locked --no-sync lb-update-clang-format
```

#### Unit Testing
Sunshine uses [Google Test](https://github.com/google/googletest) for unit testing. Google Test is included in the
repo as a submodule. The test sources are located in the `./tests` directory.

The tests need to be compiled into an executable, and then run. The tests are built using the normal build process, but
can be disabled by setting the `BUILD_TESTS` CMake option to `OFF`.

Run the suite from the repository root. CTest runs `test_sunshine` in the build tree's `tests` directory
and writes the GoogleTest report to `build/tests/test_results.xml`.

```bash
ctest --test-dir build --output-on-failure --no-tests=error
```

On headless Linux with CMake 3.29 or newer, pass `'-DCMAKE_TEST_LAUNCHER=xvfb-run;-a'` when configuring
the build. With older CMake versions, prefix the CTest command with `xvfb-run -a`.

To select a subset of tests, set `GTEST_FILTER` (for example, `GTEST_FILTER='ConfigHttpTest.*'`).

To list and select individual cases with CTest, configure with `-DSUNSHINE_DISCOVER_TESTS=ON` and rebuild.
This mode runs each case in a separate process and skips the combined XML report.

```bash
ctest --test-dir build -N
ctest --test-dir build -R '^ConfigHttpTest[.]' --output-on-failure
```

To see all available options, run the tests with the `--help` flag.

```bash
./build/tests/test_sunshine --help
```

> [!TIP]
> See the googletest [FAQ](https://google.github.io/googletest/faq.html) for more information on how to use Google Test.

We use [gcovr](https://www.gcovr.com) to generate code coverage reports,
and [Codecov](https://about.codecov.io) to analyze the reports for all PRs and commits.

Codecov will fail a PR if the total coverage is reduced too much, or if not enough of the diff is covered by tests.
In some cases, the code cannot be covered when running the tests inside of GitHub runners. For example, any test that
needs access to the GPU will not be able to run. In these cases, the coverage can be omitted by adding comments to the
code. See the [gcovr documentation](https://gcovr.com/en/stable/guide/exclusion-markers.html#exclusion-markers) for
more information.

Even if your changes cannot be covered in the CI, we still encourage you to write the tests for them. This will allow
maintainers to run the tests locally.

[crowdin-url]: https://translate.lizardbyte.dev
