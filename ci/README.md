# CI gates

Routine CI runs all aggregate CTests once per Linux/Windows Debug/Release configuration. A test repeated on four configurations is four executions, not four distinct scenarios.

When adding or changing a component's standalone CMake entry point or direct build configuration, manually dispatch the existing **LedgerForge C++ CI** workflow on the exact reviewed branch, setting its optional `components` input to the component name(s) from [standalone-components.json](standalone-components.json). An empty input runs the ordinary four aggregate profiles; a nonempty selection runs only the selected standalone profiles. Use `all` for the final full standalone release gate. Manual standalone mode validates the selection and exact test registration. Ordinary product source changes use aggregate CI, not every dependent standalone repetition.

The prior `standalone-evidence.json` and `verify_standalone_evidence.py` files are retained unchanged as historical INT03 evidence. They are no longer active routine CI controls. No test cases were removed from the aggregate suite by this policy.
