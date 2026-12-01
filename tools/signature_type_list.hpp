#ifndef XBUFFER_SIGNATURE_TYPE_LIST_HPP
#define XBUFFER_SIGNATURE_TYPE_LIST_HPP

#define XBUFFER_SIGNATURE_TYPE_LIST(X) \
    X(xbuffer::signature::catalog::ScalarRecord, "catalog.ScalarRecord") \
    X(xbuffer::signature::catalog::NestedValue, "catalog.NestedValue") \
    X(xbuffer::signature::catalog::WireCatalogRoot, "catalog.WireCatalogRoot") \
    X(xbuffer::signature::catalog::OptionalRecord, "catalog.OptionalRecord") \
    X(xbuffer::signature::catalog::VariantRecord, "catalog.VariantRecord")

#endif // XBUFFER_SIGNATURE_TYPE_LIST_HPP
