#ifndef XOFFSET_SIGNATURE_TYPE_LIST_HPP
#define XOFFSET_SIGNATURE_TYPE_LIST_HPP

#define XOFFSET_SIGNATURE_TYPE_LIST(X) \
    X(xoffset::signature::catalog::ScalarRecord, "catalog.ScalarRecord") \
    X(xoffset::signature::catalog::NestedValue, "catalog.NestedValue") \
    X(xoffset::signature::catalog::WireCatalogRoot, "catalog.WireCatalogRoot") \
    X(xoffset::signature::catalog::OptionalRecord, "catalog.OptionalRecord") \
    X(xoffset::signature::catalog::VariantRecord, "catalog.VariantRecord")

#endif // XOFFSET_SIGNATURE_TYPE_LIST_HPP
