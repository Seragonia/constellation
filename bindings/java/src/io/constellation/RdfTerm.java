package io.constellation;

/** An RDF term: kind (IRI, BLANK, LITERAL), lexical form, datatype IRI, language tag and base direction. */
public final class RdfTerm {
    public static final int IRI = 1, BLANK = 2, LITERAL = 3;
    public static final int DIR_NONE = 0, DIR_LTR = 1, DIR_RTL = 2;
    private final int kind, direction;
    private final String lexical, datatype, language;

    public RdfTerm(int kind, String lexical, String datatype, String language, int direction) {
        this.kind = kind;
        this.lexical = lexical;
        this.datatype = datatype;
        this.language = language;
        this.direction = direction;
    }

    public int kind() { return kind; }
    public String lexical() { return lexical; }
    public String datatype() { return datatype; }
    public String language() { return language; }
    public int direction() { return direction; }

    @Override
    public boolean equals(Object o) {
        if (!(o instanceof RdfTerm)) return false;
        RdfTerm t = (RdfTerm) o;
        return kind == t.kind && direction == t.direction && lexical.equals(t.lexical) && datatype.equals(t.datatype)
                && language.equals(t.language);
    }

    @Override
    public int hashCode() { return java.util.Objects.hash(kind, lexical, datatype, language, direction); }
}
