# Features

This section documents the key features and implementation details of SAST Readium, providing insights into the application's capabilities and technical architecture.

## Overview

SAST Readium is designed as a modern, high-performance PDF reader with a focus on user experience and technical excellence. The features documented here showcase the application's capabilities and the engineering decisions behind them.

## Documentation in this Section

### [Ask PDF](ask-pdf.md)

Local document evidence search with optional Ollama embeddings and chat:

- SQLite FTS5 lexical index with natural-language query handling
- Optional local embedding and vector retrieval
- Optional local answer generation with validated page citations
- Persistent index with explicit clearing and privacy notes

### [Page Overlay Coordinate Unification RFC](pdf-page-coordinate-unification-rfc.md)

Approved contract for one shared page-space geometry, the removal of the search
projection, and moving single-page rendering onto the continuous canvas behind
`viewer.unifiedSinglePageBackend`.

### [Single-page View Design](single-page-view-design.md)

Behavioral expectations, corner cases, execution flows, data constraints, and an
explicit comparison with the assertions in existing tests.

### [Thumbnail System](thumbnail-system.md)

Comprehensive documentation of the Chrome-style PDF thumbnail system:

- **High-Performance Design**: Virtual scrolling with QAbstractListModel
- **Modern UI**: Chrome-style design with rounded corners and shadows
- **Smart Loading**: Intelligent lazy loading and async thumbnail generation
- **Responsive Interface**: Hover and selection state animations
- **Theme Support**: Light and dark theme compatibility
- **Memory Optimization**: Efficient caching and memory management

## Feature Highlights

### 🎨 Modern User Interface

- Chrome-inspired design language
- Smooth animations and transitions
- Responsive layout design
- Accessibility considerations

### ⚡ High Performance

- Optimized rendering pipeline
- Efficient memory management
- Asynchronous operations
- Virtual scrolling for large documents

### 🔧 Technical Excellence

- Qt6-based architecture
- Model-View pattern implementation
- Cross-platform compatibility
- Comprehensive error handling

## Implementation Philosophy

The features in SAST Readium are built with several key principles:

1. **Performance First**: Every feature is designed with performance in mind
2. **User Experience**: Intuitive and responsive interface design
3. **Code Quality**: Clean, maintainable, and well-documented code
4. **Cross-Platform**: Consistent behavior across all supported platforms

## Future Features

This section will be expanded as new features are implemented and documented. Planned additions include:

- Advanced search functionality
- Annotation system
- Bookmark management
- Plugin architecture

## Contributing

When implementing new features, please ensure:

- Comprehensive documentation is added to this section
- Performance considerations are documented
- Cross-platform compatibility is verified
- User experience guidelines are followed

## Next Steps

- Review the [Thumbnail System](thumbnail-system.md) for a detailed example of feature implementation
- Explore the codebase to understand the technical architecture
- Consider contributing new features or improvements
