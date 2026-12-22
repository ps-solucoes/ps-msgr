// SPDX-License-Identifier: Apache-2.0
#if NET
// A library built against the netstandard2.1 build names the type below in its calls to
// init accessors; in a net10.0 app those calls bind to this build.
[assembly: System.Runtime.CompilerServices.TypeForwardedTo(typeof(System.Runtime.CompilerServices.IsExternalInit))]
#else
namespace System.Runtime.CompilerServices;

// netstandard2.1 lacks it; records and init accessors need it.
internal static class IsExternalInit { }
#endif
